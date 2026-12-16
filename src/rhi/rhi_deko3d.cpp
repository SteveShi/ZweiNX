#include "rhi/rhi_deko3d.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>
#include <switch.h>

namespace zweinx::rhi {
namespace {

constexpr uint32_t kCmdBufSize = 4u * 1024u * 1024u;
constexpr uint32_t kUploadCmdSize = 64u * 1024u;
constexpr uint32_t kDataPoolSize = 32u * 1024u * 1024u;
constexpr uint32_t kDynamicRingSize = 16u * 1024u * 1024u;
constexpr uint32_t kTexPoolSize = 256u * 1024u * 1024u;
constexpr uint32_t kStagingPoolSize = 16u * 1024u * 1024u;
constexpr uint32_t kCodePoolSize = 2u * 1024u * 1024u;
constexpr uint32_t kVsUboSize = 192u * 16u;
constexpr uint32_t kPsUboSize = 16u * 16u;
constexpr uint32_t kUboPoolSize = DK_MEMBLOCK_ALIGNMENT;

struct DkshHeader {
    uint32_t magic;
    uint32_t header_sz;
    uint32_t control_sz;
    uint32_t code_sz;
    uint32_t programs_off;
    uint32_t num_programs;
};

uint32_t align_up(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

DkBlendFactor map_d3d_blend(uint8_t f) {
    switch (f) {
        case 1: return DkBlendFactor_Zero;
        case 2: return DkBlendFactor_One;
        case 3: return DkBlendFactor_SrcColor;
        case 4: return DkBlendFactor_InvSrcColor;
        case 5: return DkBlendFactor_SrcAlpha;
        case 6: return DkBlendFactor_InvSrcAlpha;
        case 7: return DkBlendFactor_DstAlpha;
        case 8: return DkBlendFactor_InvDstAlpha;
        case 9: return DkBlendFactor_DstColor;
        case 10: return DkBlendFactor_InvDstColor;
        case 11: return DkBlendFactor_SrcAlphaSaturate;
        default: return DkBlendFactor_One;
    }
}

} // namespace

Deko3dBackend::~Deko3dBackend() {
    shutdown();
}

bool Deko3dBackend::load_dksh_file(const std::string& path, dk::Shader& out_shader) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    DkshHeader hdr{};
    if (std::fread(&hdr, sizeof(hdr), 1, fp) != 1 || hdr.control_sz == 0 || hdr.code_sz == 0) {
        std::fclose(fp);
        return false;
    }
    std::vector<uint8_t> ctrl(hdr.control_sz);
    std::fseek(fp, 0, SEEK_SET);
    if (std::fread(ctrl.data(), 1, hdr.control_sz, fp) != hdr.control_sz) {
        std::fclose(fp);
        return false;
    }
    const uint32_t aligned_off = align_up(code_cursor_, DK_SHADER_CODE_ALIGNMENT);
    if (aligned_off + hdr.code_sz + DK_SHADER_CODE_UNUSABLE_SIZE > kCodePoolSize) {
        std::fclose(fp);
        return false;
    }
    auto* dst = static_cast<uint8_t*>(code_memblock_.getCpuAddr()) + aligned_off;
    const size_t nread = std::fread(dst, 1, hdr.code_sz, fp);
    std::fclose(fp);
    if (nread != hdr.code_sz) return false;

    dk::ShaderMaker{code_memblock_, aligned_off}
        .setControl(ctrl.data())
        .setProgramId(0)
        .initialize(out_shader);
    code_cursor_ = aligned_off + hdr.code_sz;
    return true;
}

void Deko3dBackend::upload_rgba_to_image(const dk::Image& img, uint32_t w, uint32_t h, const void* data, size_t size) {
    if (!initialized_ || !data || w == 0 || h == 0) return;
    const size_t bytes = std::min(size, static_cast<size_t>(w) * h * 4u);
    if (bytes > kStagingPoolSize) return;

    std::memcpy(staging_memblock_.getCpuAddr(), data, bytes);
    queue_.waitIdle();
    upload_cmdbuf_.clear();
    dk::ImageView view{img};
    const DkCopyBuf src{staging_memblock_.getGpuAddr(), 0, 0};
    const DkImageRect rect{0, 0, 0, w, h, 1};
    upload_cmdbuf_.copyBufferToImage(src, view, rect);
    upload_cmdbuf_.barrier(DkBarrier_Primitives, DkInvalidateFlags_Image);
    queue_.submitCommands(upload_cmdbuf_.finishList());
    queue_.waitIdle();
}

void Deko3dBackend::bind_active_render_target() {
    if (!initialized_ || !in_frame_ || current_slot_ < 0) return;
    if (active_rt_ != 0) {
        auto it = textures_.find(active_rt_);
        if (it != textures_.end() && it->second.render_target) {
            dk::ImageView color_target{it->second.image};
            cmdbuf_.bindRenderTargets(&color_target, nullptr);
            const DkViewport vp{0.0f, 0.0f, static_cast<float>(it->second.width), static_cast<float>(it->second.height), 0.0f, 1.0f};
            const DkScissor sc{0, 0, it->second.width, it->second.height};
            cmdbuf_.setViewports(0, {vp});
            cmdbuf_.setScissors(0, {sc});
            return;
        }
    }
    dk::ImageView color_target{framebuffers_[current_slot_]};
    dk::ImageView depth_target{depth_buffer_};
    cmdbuf_.bindRenderTargets(&color_target, &depth_target);
    const DkViewport vp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    const DkScissor sc{0, 0, width_, height_};
    cmdbuf_.setViewports(0, {vp});
    cmdbuf_.setScissors(0, {sc});
}

bool Deko3dBackend::init(uint32_t width, uint32_t height) {
    if (initialized_) return true;
    width_ = width;
    height_ = height;
    std::printf("[Deko3d] init %ux%u start\n", width_, height_);
    std::fflush(stdout);

    device_ = dk::DeviceMaker{}
        .setFlags(DkDeviceFlags_DepthMinusOneToOne | DkDeviceFlags_OriginLowerLeft)
        .create();
    queue_ = dk::QueueMaker{device_}.setFlags(DkQueueFlags_Graphics).create();
    std::printf("[Deko3d] device+queue ok\n");
    std::fflush(stdout);

    dk::ImageLayout fb_layout;
    dk::ImageLayoutMaker{device_}
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(width_, height_)
        .initialize(fb_layout);

    dk::ImageLayout depth_layout;
    dk::ImageLayoutMaker{device_}
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_HwCompression)
        .setFormat(DkImageFormat_Z24S8)
        .setDimensions(width_, height_)
        .initialize(depth_layout);

    const uint32_t fb_size = align_up(static_cast<uint32_t>(fb_layout.getSize()), DK_MEMBLOCK_ALIGNMENT);
    const uint32_t depth_size = align_up(static_cast<uint32_t>(depth_layout.getSize()), DK_MEMBLOCK_ALIGNMENT);
    fb_memblock_ = dk::MemBlockMaker{device_, kNumFramebuffers * fb_size + depth_size}
        .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
        .create();

    std::array<DkImage const*, kNumFramebuffers> swap_imgs{};
    for (uint32_t i = 0; i < kNumFramebuffers; ++i) {
        framebuffers_[i].initialize(fb_layout, fb_memblock_, i * fb_size);
        swap_imgs[i] = &framebuffers_[i];
    }
    depth_buffer_.initialize(depth_layout, fb_memblock_, kNumFramebuffers * fb_size);

    swapchain_ = dk::SwapchainMaker{device_, nwindowGetDefault(), swap_imgs}.create();

    tex_memblock_ = dk::MemBlockMaker{device_, kTexPoolSize}
        .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
        .create();
    staging_memblock_ = dk::MemBlockMaker{device_, kStagingPoolSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();
    code_memblock_ = dk::MemBlockMaker{device_, kCodePoolSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code)
        .create();

    const uint32_t img_desc_bytes = align_up(kMaxTextures * sizeof(DkImageDescriptor), DK_SAMPLER_DESCRIPTOR_ALIGNMENT);
    const uint32_t samp_desc_bytes = kMaxSamplers * sizeof(DkSamplerDescriptor);
    sampler_set_offset_ = img_desc_bytes;
    desc_memblock_ = dk::MemBlockMaker{device_, align_up(img_desc_bytes + samp_desc_bytes, DK_MEMBLOCK_ALIGNMENT)}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();

    ubo_memblock_ = dk::MemBlockMaker{device_, kUboPoolSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();

    cmdbuf_memblock_ = dk::MemBlockMaker{device_, kCmdBufSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();
    cmdbuf_ = dk::CmdBufMaker{device_}.create();
    cmdbuf_.addMemory(cmdbuf_memblock_, 0, kCmdBufSize);

    upload_cmd_memblock_ = dk::MemBlockMaker{device_, kUploadCmdSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();
    upload_cmdbuf_ = dk::CmdBufMaker{device_}.create();
    upload_cmdbuf_.addMemory(upload_cmd_memblock_, 0, kUploadCmdSize);

    data_memblock_ = dk::MemBlockMaker{device_, kDataPoolSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();
    dynamic_ring_memblock_ = dk::MemBlockMaker{device_, kDynamicRingSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();

    // Default linear + clamp sampler at slot 0.
    auto* samp_descs = reinterpret_cast<dk::SamplerDescriptor*>(
        static_cast<uint8_t*>(desc_memblock_.getCpuAddr()) + sampler_set_offset_);
    dk::Sampler default_sampler;
    default_sampler.setFilter(DkFilter_Linear, DkFilter_Linear);
    default_sampler.setWrapMode(DkWrapMode_ClampToEdge, DkWrapMode_ClampToEdge, DkWrapMode_ClampToEdge);
    samp_descs[0].initialize(default_sampler);

    initialized_ = true;

    // 1x1 opaque white fallback texture at image descriptor slot 0.
    dk::ImageLayout white_layout;
    dk::ImageLayoutMaker{device_}
        .setFlags(DkImageFlags_Usage2DEngine)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(1, 1)
        .initialize(white_layout);
    const uint32_t white_off = align_up(tex_cursor_, static_cast<uint32_t>(white_layout.getAlignment()));
    white_image_.initialize(white_layout, tex_memblock_, white_off);
    tex_cursor_ = white_off + static_cast<uint32_t>(white_layout.getSize());
    auto* img_descs = reinterpret_cast<dk::ImageDescriptor*>(desc_memblock_.getCpuAddr());
    img_descs[0].initialize(dk::ImageView{white_image_});
    const uint32_t white_px = 0xffffffffu;
    upload_rgba_to_image(white_image_, 1, 1, &white_px, 4);

    // Load precompiled default UI/2D shaders from romfs or SD.
    const bool vs_ok = load_dksh_file("romfs:/shaders/default_ui_vsh.dksh", default_vs_) ||
                       load_dksh_file("sdmc:/switch/ZweiNX/shaders/default_ui_vsh.dksh", default_vs_);
    const bool fs_ok = load_dksh_file("romfs:/shaders/default_ui_fsh.dksh", default_fs_) ||
                       load_dksh_file("sdmc:/switch/ZweiNX/shaders/default_ui_fsh.dksh", default_fs_);
    default_shaders_loaded_ = vs_ok && fs_ok;
    std::printf("[Deko3d] init complete | vs_ok=%d fs_ok=%d\n", vs_ok ? 1 : 0, fs_ok ? 1 : 0);
    std::fflush(stdout);

    return true;
}

void Deko3dBackend::shutdown() {
    if (!initialized_) return;
    queue_.waitIdle();
    swapchain_.destroy();
    upload_cmdbuf_.destroy();
    cmdbuf_.destroy();
    dynamic_ring_memblock_.destroy();
    data_memblock_.destroy();
    upload_cmd_memblock_.destroy();
    cmdbuf_memblock_.destroy();
    ubo_memblock_.destroy();
    desc_memblock_.destroy();
    code_memblock_.destroy();
    staging_memblock_.destroy();
    tex_memblock_.destroy();
    fb_memblock_.destroy();
    queue_.destroy();
    device_.destroy();
    buffers_.clear();
    textures_.clear();
    initialized_ = false;
    in_frame_ = false;
}

void Deko3dBackend::begin_frame() {
    if (!initialized_) return;
    if (!in_frame_) {
        current_slot_ = queue_.acquireImage(swapchain_);
        cmdbuf_.clear();
        dynamic_ring_cursor_ = 0;
        in_frame_ = true;
        cmdbuf_.bindImageDescriptorSet(desc_memblock_.getGpuAddr(), kMaxTextures);
        cmdbuf_.bindSamplerDescriptorSet(desc_memblock_.getGpuAddr() + sampler_set_offset_, kMaxSamplers);
        cmdbuf_.bindUniformBuffer(DkStage_Vertex, 0, ubo_memblock_.getGpuAddr(), kVsUboSize);
        cmdbuf_.bindUniformBuffer(DkStage_Fragment, 0, ubo_memblock_.getGpuAddr() + kVsUboSize, kPsUboSize);
        dk::RasterizerState rs;
        rs.setCullMode(DkFace_None);
        cmdbuf_.bindRasterizerState(rs);
        dk::ColorWriteState cws;
        cmdbuf_.bindColorWriteState(cws);
        dk::ColorState cs;
        cmdbuf_.bindColorState(cs);
        dk::DepthStencilState ds;
        ds.setDepthTestEnable(false);
        ds.setDepthWriteEnable(false);
        ds.setDepthCompareOp(DkCompareOp_Lequal);
        cmdbuf_.bindDepthStencilState(ds);
        if (default_shaders_loaded_) {
            cmdbuf_.bindShaders(DkStageFlag_GraphicsMask, {&default_vs_, &default_fs_});
        }
        const std::array<DkVtxAttribState, 3> attribs{{
            DkVtxAttribState{0, 0, 0, DkVtxAttribSize_3x32, DkVtxAttribType_Float, 0},
            DkVtxAttribState{0, 0, 12, DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0},
            DkVtxAttribState{0, 0, 20, DkVtxAttribSize_4x32, DkVtxAttribType_Float, 0},
        }};
        cmdbuf_.bindVtxAttribState(attribs);
    }
    bind_active_render_target();
}

void Deko3dBackend::end_frame_and_present() {
    if (!initialized_ || !in_frame_ || current_slot_ < 0) return;
    cmdbuf_.barrier(DkBarrier_Fragments, 0);
    queue_.submitCommands(cmdbuf_.finishList());
    queue_.presentImage(swapchain_, current_slot_);
    // Wait for GPU completion so dynamic_ring_memblock_ resets safely next frame.
    queue_.waitIdle();
    static uint32_t s_present_log = 0;
    ++s_present_log;
    if (s_present_log <= 3u || (s_present_log % 300u) == 0u) {
        std::printf("[Deko3d] presented frame #%u | texPool=%u MiB\n",
                    s_present_log, tex_cursor_ / (1024u * 1024u));
        std::fflush(stdout);
    }
    current_slot_ = -1;
    in_frame_ = false;
}

void Deko3dBackend::set_viewport(const Viewport& vp) {
    if (!initialized_ || !in_frame_) return;
    const DkViewport dkvp{vp.x, vp.y, vp.width, vp.height, vp.min_depth, vp.max_depth};
    cmdbuf_.setViewports(0, {dkvp});
}

void Deko3dBackend::clear(uint32_t flags, uint32_t argb, float depth, uint8_t stencil) {
    if (!initialized_ || !in_frame_) return;
    if (flags & 1u) {
        const float r = static_cast<float>((argb >> 16) & 0xffu) / 255.0f;
        const float g = static_cast<float>((argb >> 8) & 0xffu) / 255.0f;
        const float b = static_cast<float>(argb & 0xffu) / 255.0f;
        const float a = static_cast<float>((argb >> 24) & 0xffu) / 255.0f;
        cmdbuf_.clearColor(0, DkColorMask_RGBA, r, g, b, a);
    }
    if ((flags & 6u) && active_rt_ == 0) {
        cmdbuf_.clearDepthStencil((flags & 2u) != 0, depth, (flags & 4u) ? 0xffu : 0u, stencil);
    }
}

BufferHandle Deko3dBackend::create_buffer(size_t size, bool dynamic, bool is_index) {
    if (dynamic) {
        const uint32_t h = next_handle_++;
        buffers_[h] = DkBuf{0, size, true, is_index, 0, 0};
        return h;
    }
    const uint32_t off = align_up(data_cursor_, 256u);
    if (off + size > kDataPoolSize) return 0;
    data_cursor_ = off + static_cast<uint32_t>(size);
    const uint32_t h = next_handle_++;
    buffers_[h] = DkBuf{off, size, false, is_index, off, size};
    return h;
}

void Deko3dBackend::update_buffer(BufferHandle h, size_t offset, const void* data, size_t size) {
    auto it = buffers_.find(h);
    if (it == buffers_.end() || !data || size == 0) return;
    if (it->second.dynamic) {
        const uint32_t ring_off = align_up(dynamic_ring_cursor_, 256u);
        if (ring_off + size > kDynamicRingSize) return;
        auto* dst = static_cast<uint8_t*>(dynamic_ring_memblock_.getCpuAddr()) + ring_off;
        std::memcpy(dst, data, size);
        it->second.active_offset = ring_off;
        it->second.active_size = size;
        dynamic_ring_cursor_ = ring_off + static_cast<uint32_t>(size);
        return;
    }
    if (offset + size > it->second.size) return;
    auto* dst = static_cast<uint8_t*>(data_memblock_.getCpuAddr()) + it->second.offset + offset;
    std::memcpy(dst, data, size);
}

void Deko3dBackend::destroy_buffer(BufferHandle h) {
    buffers_.erase(h);
}

TextureHandle Deko3dBackend::create_texture(uint32_t width, uint32_t height, TextureFormat /*fmt*/, bool render_target) {
    if (!initialized_ || width == 0 || height == 0 || next_desc_slot_ >= kMaxTextures) return 0;
    dk::ImageLayout layout;
    uint32_t img_flags = DkImageFlags_Usage2DEngine;
    if (render_target) img_flags |= DkImageFlags_UsageRender;
    dk::ImageLayoutMaker{device_}
        .setFlags(img_flags)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(width, height)
        .initialize(layout);

    const uint32_t align = std::max<uint32_t>(static_cast<uint32_t>(layout.getAlignment()), 256u);
    const uint32_t off = align_up(tex_cursor_, align);
    const uint32_t sz = static_cast<uint32_t>(layout.getSize());
    if (off + sz > kTexPoolSize) return 0;

    DkTex tex{};
    tex.image.initialize(layout, tex_memblock_, off);
    tex.width = width;
    tex.height = height;
    tex.desc_slot = next_desc_slot_++;
    tex.render_target = render_target;
    tex_cursor_ = off + sz;

    auto* img_descs = reinterpret_cast<dk::ImageDescriptor*>(desc_memblock_.getCpuAddr());
    img_descs[tex.desc_slot].initialize(dk::ImageView{tex.image});

    const uint32_t h = next_handle_++;
    textures_[h] = tex;
    return h;
}

void Deko3dBackend::update_texture(TextureHandle h, const void* data, size_t size) {
    auto it = textures_.find(h);
    if (it == textures_.end() || !data) return;
    upload_rgba_to_image(it->second.image, it->second.width, it->second.height, data, size);
}

void Deko3dBackend::destroy_texture(TextureHandle h) {
    textures_.erase(h);
}

void Deko3dBackend::set_render_target(TextureHandle color, TextureHandle /*depth*/) {
    active_rt_ = color;
    if (in_frame_) {
        cmdbuf_.barrier(DkBarrier_Fragments, DkInvalidateFlags_Image);
        bind_active_render_target();
    }
}

ShaderHandle Deko3dBackend::load_shader_pair(uint32_t /*vs_id*/, uint32_t /*ps_id*/) {
    return 1;
}

void Deko3dBackend::bind_shaders(ShaderHandle /*pair*/) {
    if (!initialized_ || !in_frame_ || !default_shaders_loaded_) return;
    cmdbuf_.bindShaders(DkStageFlag_GraphicsMask, {&default_vs_, &default_fs_});
}

void Deko3dBackend::set_vs_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) {
    if (!initialized_ || !in_frame_ || !vec4_data || start_reg + vec4_count > 192u) return;
    cmdbuf_.pushConstants(ubo_memblock_.getGpuAddr(), kVsUboSize, start_reg * 16u, vec4_count * 16u, vec4_data);
}

void Deko3dBackend::set_ps_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) {
    if (!initialized_ || !in_frame_ || !vec4_data || start_reg + vec4_count > 16u) return;
    cmdbuf_.pushConstants(ubo_memblock_.getGpuAddr() + kVsUboSize, kPsUboSize, start_reg * 16u, vec4_count * 16u, vec4_data);
}

void Deko3dBackend::set_blend_state(const BlendState& state) {
    if (!initialized_ || !in_frame_) return;
    dk::ColorState cs;
    cs.setBlendEnable(0, state.enabled);
    cmdbuf_.bindColorState(cs);
    dk::BlendState bs;
    bs.srcColorBlendFactor = map_d3d_blend(state.src_factor);
    bs.dstColorBlendFactor = map_d3d_blend(state.dst_factor);
    bs.srcAlphaBlendFactor = DkBlendFactor_One;
    bs.dstAlphaBlendFactor = DkBlendFactor_Zero;
    cmdbuf_.bindBlendStates(0, {bs});
}

void Deko3dBackend::set_depth_state(const DepthState& state) {
    if (!initialized_ || !in_frame_) return;
    dk::DepthStencilState ds;
    ds.setDepthTestEnable(state.test_enabled);
    ds.setDepthWriteEnable(state.write_enabled);
    ds.setDepthCompareOp(DkCompareOp_Lequal);
    cmdbuf_.bindDepthStencilState(ds);
}

void Deko3dBackend::bind_texture(uint32_t stage, TextureHandle tex) {
    if (stage == 0) bound_tex0_ = tex;
    if (!initialized_ || !in_frame_) return;
    uint32_t slot = 0;
    auto it = textures_.find(tex);
    if (it != textures_.end()) slot = it->second.desc_slot;
    cmdbuf_.bindTextures(DkStage_Fragment, stage, {dkMakeTextureHandle(slot, 0)});
}

void Deko3dBackend::draw_indexed(PrimitiveTopology /*topo*/, BufferHandle vb, uint32_t stride, BufferHandle ib, uint32_t index_count) {
    if (!initialized_ || !in_frame_ || !default_shaders_loaded_) return;
    auto vbit = buffers_.find(vb);
    auto ibit = buffers_.find(ib);
    if (vbit == buffers_.end() || ibit == buffers_.end()) return;
    uint32_t slot = 0;
    auto tit = textures_.find(bound_tex0_);
    if (tit != textures_.end()) slot = tit->second.desc_slot;
    cmdbuf_.bindTextures(DkStage_Fragment, 0, {dkMakeTextureHandle(slot, 0)});

    const DkGpuAddr vb_base = vbit->second.dynamic ? dynamic_ring_memblock_.getGpuAddr() : data_memblock_.getGpuAddr();
    const DkGpuAddr ib_base = ibit->second.dynamic ? dynamic_ring_memblock_.getGpuAddr() : data_memblock_.getGpuAddr();
    const uint32_t vb_off = vbit->second.dynamic ? vbit->second.active_offset : vbit->second.offset;
    const uint32_t vb_sz = static_cast<uint32_t>(vbit->second.dynamic ? vbit->second.active_size : vbit->second.size);
    const uint32_t ib_off = ibit->second.dynamic ? ibit->second.active_offset : ibit->second.offset;
    if (vb_sz == 0) return;

    cmdbuf_.bindVtxBuffer(0, vb_base + vb_off, vb_sz);
    cmdbuf_.bindVtxBufferState({DkVtxBufferState{stride, 0}});
    cmdbuf_.bindIdxBuffer(DkIdxFormat_Uint16, ib_base + ib_off);
    cmdbuf_.drawIndexed(DkPrimitive_Triangles, index_count, 1, 0, 0, 0);
}

} // namespace zweinx::rhi
