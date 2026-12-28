#include "rhi/rhi_deko3d.hpp"
#include "runtime/recomp_profiler.hpp"
#include "shaders/shader_table.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <switch.h>

namespace zweinx::rhi {
namespace {

constexpr uint32_t kCmdBufSize = 4u * 1024u * 1024u;
constexpr uint32_t kUploadCmdSize = 64u * 1024u;
constexpr uint32_t kDataPoolSize = 64u * 1024u * 1024u;
constexpr uint32_t kDynamicRingSize = 32u * 1024u * 1024u;
constexpr uint32_t kTexPoolSize = 384u * 1024u * 1024u;
constexpr uint32_t kStagingPoolSize = 32u * 1024u * 1024u;
constexpr uint32_t kCodePoolSize = 4u * 1024u * 1024u;
constexpr uint32_t kVsUboCopySize = 97u * 16u; // u_c[0..95] guest constants + u_c[96].x yFlip.
constexpr uint32_t kVsUboSize = 1792u; // Aligned to DK_UNIFORM_BUF_ALIGNMENT (256 B) for bindUniformBuffer.
constexpr uint32_t kPsUboCopySize = 20u * 16u;
constexpr uint32_t kPsUboSize = 512u; // Aligned to DK_UNIFORM_BUF_ALIGNMENT (256 B) for bindUniformBuffer.
constexpr uint32_t kUboRingSize = 8u * 1024u * 1024u;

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

uint32_t calc_mip_levels(uint32_t w, uint32_t h, bool render_target) {
    if (render_target || w < 64u || h < 64u) return 1u;
    if ((w & (w - 1u)) != 0u || (h & (h - 1u)) != 0u) return 1u;
    uint32_t levels = 1u;
    uint32_t m = std::min(w, h);
    while (m > 4u && levels < 8u) {
        m >>= 1;
        ++levels;
    }
    return levels;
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

DkBlendOp map_d3d_blend_op(uint8_t op) {
    switch (op) {
        case 2: return DkBlendOp_Sub;
        case 3: return DkBlendOp_RevSub;
        case 4: return DkBlendOp_Min;
        case 5: return DkBlendOp_Max;
        default: return DkBlendOp_Add;
    }
}

DkCompareOp map_d3d_cmp(uint8_t f) {
    if (f >= 1u && f <= 8u) return static_cast<DkCompareOp>(f);
    return DkCompareOp_Lequal;
}

} // namespace

void Deko3dBackend::PoolAllocator::reset(uint32_t cap) {
    capacity = cap;
    used_bytes = 0;
    free_blocks.clear();
    if (cap > 0) free_blocks[0] = cap;
}

uint32_t Deko3dBackend::PoolAllocator::alloc(uint32_t size, uint32_t align) {
    if (size == 0) return UINT32_MAX;
    const uint32_t eff_align = std::max(align, 256u);
    const uint32_t alloc_sz = align_up(size, 256u);
    for (auto it = free_blocks.begin(); it != free_blocks.end(); ++it) {
        const uint32_t blk_start = it->first;
        const uint32_t blk_size = it->second;
        const uint32_t aligned = align_up(blk_start, eff_align);
        const uint64_t pad = static_cast<uint64_t>(aligned) - blk_start;
        if (pad + alloc_sz > blk_size) continue;
        free_blocks.erase(it);
        if (pad > 0) free_blocks[blk_start] = static_cast<uint32_t>(pad);
        const uint32_t tail_start = aligned + alloc_sz;
        const uint32_t blk_end = blk_start + blk_size;
        if (tail_start < blk_end) free_blocks[tail_start] = blk_end - tail_start;
        used_bytes += alloc_sz;
        return aligned;
    }
    return UINT32_MAX;
}

void Deko3dBackend::PoolAllocator::free(uint32_t offset, uint32_t size) {
    if (size == 0) return;
    uint32_t start = offset;
    uint32_t sz = align_up(size, 256u);
    used_bytes = (used_bytes >= sz) ? (used_bytes - sz) : 0u;

    auto next = free_blocks.lower_bound(start);
    if (next != free_blocks.end() && start + sz == next->first) {
        sz += next->second;
        next = free_blocks.erase(next);
    }
    if (next != free_blocks.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == start) {
            prev->second += sz;
            return;
        }
    }
    free_blocks[start] = sz;
}

Deko3dBackend::~Deko3dBackend() {
    shutdown();
}

void Deko3dBackend::on_cmdbuf_add_mem(void* user_data, DkCmdBuf cmdbuf, size_t min_req_size) {
    auto* ctx = static_cast<CmdBufOverflowCtx*>(user_data);
    if (!ctx || !ctx->self) return;
    Deko3dBackend& self = *ctx->self;
    const uint32_t min_chunk = (ctx->slot < 0) ? kUploadCmdSize : (1024u * 1024u);
    const uint32_t alloc_sz = align_up(static_cast<uint32_t>(std::max<size_t>(min_req_size, min_chunk)), DK_MEMBLOCK_ALIGNMENT);
    dk::UniqueMemBlock blk = dk::MemBlockMaker{self.device_, alloc_sz}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();
    dkCmdBufAddMemory(cmdbuf, blk, 0, alloc_sz);
    if (ctx->slot < 0) {
        self.upload_cmd_overflow_.push_back(std::move(blk));
    } else if (static_cast<uint32_t>(ctx->slot) < kMaxInFlight) {
        self.cmdbuf_overflow_[static_cast<uint32_t>(ctx->slot)].push_back(std::move(blk));
    }
}

void Deko3dBackend::reset_cmdbuf_if_overflowed(int slot) {
    if (slot < 0) {
        if (upload_cmd_overflow_.empty()) return;
        upload_cmdbuf_.destroy();
        upload_cmd_overflow_.clear();
        upload_cmdbuf_ = dk::CmdBufMaker{device_}
            .setUserData(&upload_cb_ctx_)
            .setCbAddMem(&Deko3dBackend::on_cmdbuf_add_mem)
            .create();
        upload_cmdbuf_.addMemory(upload_cmd_memblock_, 0, kUploadCmdSize);
    } else if (static_cast<uint32_t>(slot) < kMaxInFlight) {
        const uint32_t s = static_cast<uint32_t>(slot);
        if (cmdbuf_overflow_[s].empty()) return;
        cmdbufs_[s].destroy();
        cmdbuf_overflow_[s].clear();
        cmdbufs_[s] = dk::CmdBufMaker{device_}
            .setUserData(&cmdbuf_cb_ctx_[s])
            .setCbAddMem(&Deko3dBackend::on_cmdbuf_add_mem)
            .create();
        cmdbufs_[s].addMemory(cmdbuf_memblocks_[s], 0, kCmdBufSize);
    }
}

void Deko3dBackend::mark_all_consts_dirty() {
    vs_ubo_dirty_ = true;
    ps_ubo_dirty_ = true;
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

void Deko3dBackend::wait_slot(uint32_t slot) {
    if (!frame_submitted_[slot]) return;
#ifdef ZWEINX_ENABLE_DEBUG
    const uint64_t t0 = armGetSystemTick();
#endif
    frame_fences_[slot].wait(-1);
#ifdef ZWEINX_ENABLE_DEBUG
    stat_wait_fence_ns_ += armTicksToNs(armGetSystemTick() - t0);
#endif
    frame_submitted_[slot] = false;
    on_slot_complete(slot);
}

void Deko3dBackend::on_slot_complete(uint32_t slot) {
#ifdef ZWEINX_ENABLE_DEBUG
    if (slot_has_gpu_query_[slot]) {
        const auto* q = reinterpret_cast<const uint64_t*>(
            static_cast<const uint8_t*>(query_memblock_.getCpuAddr()) + slot * (kMaxGpuPasses + 2u) * 16u);
#ifdef ZWEINX_PROFILE_RECOMP
        const uint32_t pcnt = slot_pass_count_[slot];
        if (pcnt > 0u && pcnt <= kMaxGpuPasses) {
            const uint64_t t_start = q[1];
            const uint64_t t_end = q[pcnt * 2u + 1u];
            if (t_end > t_start) {
                stat_gpu_ns_ += dkTimestampToNs(t_end - t_start);
                ++stat_gpu_frames_;
                last_pass_count_ = pcnt;
                for (uint32_t p = 0; p < pcnt; ++p) {
                    last_passes_[p] = slot_passes_[slot][p];
                    const uint64_t pt0 = q[p * 2u + 1u];
                    const uint64_t pt1 = q[(p + 1u) * 2u + 1u];
                    last_pass_ms_[p] = (pt1 > pt0) ? (static_cast<double>(dkTimestampToNs(pt1 - pt0)) * 1e-6) : 0.0;
                }
            }
        }
        slot_pass_count_[slot] = 0;
#else
        const uint64_t t_start = q[1];
        const uint64_t t_end = q[3];
        if (t_end > t_start) {
            stat_gpu_ns_ += dkTimestampToNs(t_end - t_start);
            ++stat_gpu_frames_;
        }
#endif
        slot_has_gpu_query_[slot] = false;
    }
#endif
    if (slot_epochs_[slot] > completed_epoch_) {
        completed_epoch_ = slot_epochs_[slot];
    }
    auto* data_cpu = static_cast<uint8_t*>(data_memblock_.getCpuAddr());
    for (BufferHandle h : slot_renamed_[slot]) {
        if (h == 0 || h >= buffers_.size() || !buffers_[h].alive) continue;
        DkBuf& b = buffers_[h];
        if (b.active_in_ring && b.active_ring_slot == slot && b.data_used_epoch <= completed_epoch_) {
            if (!b.shadow.empty()) {
                std::memcpy(data_cpu + b.offset, b.shadow.data(), b.size);
                b.shadow.clear();
                b.shadow.shrink_to_fit();
            }
            b.active_in_ring = false;
            buf_cache_dirty_ = true;
        }
    }
    slot_renamed_[slot].clear();
    for (const auto& r : retire_queues_[slot]) {
        if (r.is_tex) {
            tex_pool_.free(r.off0, r.sz0);
            if (r.sz1 > 0) tex_pool_.free(r.off1, r.sz1);
            if (r.desc_slot > 0) free_desc_slots_.push_back(r.desc_slot);
        } else {
            data_pool_.free(r.off0, r.sz0);
        }
    }
    retire_queues_[slot].clear();
    ubo_ring_cursors_[slot] = 0;
    dynamic_ring_cursors_[slot] = 0;
    staging_cursors_[slot] = 0;
    reset_cmdbuf_if_overflowed(static_cast<int>(slot));
}

void Deko3dBackend::flush_upload_batch() {
    if (!initialized_ || !upload_batch_open_) return;
    upload_batch_open_ = false;
    upload_staging_cursor_ = 0;
    upload_cmdbuf_.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    queue_.submitCommands(upload_cmdbuf_.finishList());
    queue_.waitIdle();
    reset_cmdbuf_if_overflowed(-1);
    images_dirty_ = true;
}

void Deko3dBackend::wait_all_idle() {
    if (!initialized_) return;
    flush_upload_batch();
    queue_.waitIdle();
    for (uint32_t i = 0; i < kMaxInFlight; ++i) {
        frame_submitted_[i] = false;
        on_slot_complete(i);
    }
    completed_epoch_ = epoch_;
    ++epoch_;
}

void Deko3dBackend::retire_or_free(const RetiredResource& r) {
    if (in_frame_) {
        retire_queues_[frame_slot_].push_back(r);
        return;
    }
    // Between frames, frame_slot_ points to the next slot; defer behind the still-in-flight previous slot.
    const uint32_t prev_slot = (frame_slot_ + kMaxInFlight - 1u) % kMaxInFlight;
    if (frame_submitted_[prev_slot]) {
        retire_queues_[prev_slot].push_back(r);
        return;
    }
    if (r.is_tex) {
        tex_pool_.free(r.off0, r.sz0);
        if (r.sz1 > 0) tex_pool_.free(r.off1, r.sz1);
        if (r.desc_slot > 0) free_desc_slots_.push_back(r.desc_slot);
    } else {
        data_pool_.free(r.off0, r.sz0);
    }
}

void Deko3dBackend::reclaim_gpu_resources() {
    if (in_frame_) {
        flush_cmdbuf_mid_frame();
    } else {
        wait_all_idle();
    }
}

void Deko3dBackend::set_output_resolution(uint32_t out_w, uint32_t out_h) {
    if (out_w == 0 || out_h == 0) return;
    pending_out_w_ = out_w;
    pending_out_h_ = out_h;
}

void Deko3dBackend::active_tex_dims(const DkTex& t, uint32_t& pw, uint32_t& ph) const {
    if (use_scaled_rt_ && t.has_scaled) {
        pw = t.scaled_w;
        ph = t.scaled_h;
    } else {
        pw = t.width;
        ph = t.height;
    }
}

const dk::Image& Deko3dBackend::active_color_image(const DkTex& t) const {
    return (use_scaled_rt_ && t.has_scaled) ? t.scaled_image : t.image;
}

const dk::Image& Deko3dBackend::active_depth_image(const DkTex& t) const {
    return (use_scaled_rt_ && t.has_scaled_depth) ? t.scaled_depth_image : t.depth_image;
}

void Deko3dBackend::apply_pending_output_resolution() {
    if (!initialized_ || in_frame_ || pending_out_w_ == 0 || pending_out_h_ == 0) return;
    const uint32_t target_w = std::clamp(pending_out_w_, 1u, width_);
    const uint32_t target_h = std::clamp(pending_out_h_, 1u, height_);
    if (target_w == out_width_ && target_h == out_height_) return;

    wait_all_idle();
    out_width_ = target_w;
    out_height_ = target_h;
    use_scaled_rt_ = (out_width_ < width_ || out_height_ < height_);

    swapchain_.setCrop(0, 0, static_cast<int32_t>(out_width_), static_cast<int32_t>(out_height_));

    auto* img_descs = reinterpret_cast<dk::ImageDescriptor*>(desc_memblock_.getCpuAddr());
    bool any_desc = false;
    for (const DkTex& t : textures_) {
        if (!t.alive || !t.has_scaled || t.is_depth_only || t.desc_slot == 0) continue;
        dk::ImageView view{active_color_image(t)};
        if (t.opaque_alpha) {
            view.setSwizzle(DkImageSwizzle_Red, DkImageSwizzle_Green, DkImageSwizzle_Blue, DkImageSwizzle_One);
        }
        img_descs[t.desc_slot].initialize(view);
        any_desc = true;
    }
    if (any_desc) descriptors_dirty_ = true;

    upload_cmdbuf_.clear();
    dk::ImageView vfb_view{virtual_fb_};
    dk::ImageView db_view{depth_buffer_};
    upload_cmdbuf_.bindRenderTargets(&vfb_view, &db_view);
    upload_cmdbuf_.setViewports(0, {DkViewport{0.0f, 0.0f, static_cast<float>(out_width_), static_cast<float>(out_height_), 0.0f, 1.0f}});
    upload_cmdbuf_.setScissors(0, {DkScissor{0, 0, out_width_, out_height_}});
    upload_cmdbuf_.clearColor(0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
    upload_cmdbuf_.clearDepthStencil(true, 1.0f, 0xffu, 0u);
    upload_cmdbuf_.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    queue_.submitCommands(upload_cmdbuf_.finishList());
    queue_.waitIdle();
    reset_cmdbuf_if_overflowed(-1);

    rt_dirty_ = true;
    images_dirty_ = true;
#ifdef ZWEINX_ENABLE_DEBUG
    std::printf("[Deko3d] output resolution -> %ux%u (logical=%ux%u scaled_rt=%d)\n",
                out_width_, out_height_, width_, height_, use_scaled_rt_ ? 1 : 0);
    std::fflush(stdout);
#endif
}

void Deko3dBackend::ensure_in_frame() {
    if (!initialized_ || in_frame_) return;
    apply_pending_output_resolution();
    flush_upload_batch();
    wait_slot(frame_slot_);
    cur_cmdbuf().clear();
    in_frame_ = true;
    slot_epochs_[frame_slot_] = epoch_;
#ifdef ZWEINX_ENABLE_DEBUG
    {
        const DkGpuAddr qbase = query_memblock_.getGpuAddr() + frame_slot_ * (kMaxGpuPasses + 2u) * 16u;
#ifdef ZWEINX_PROFILE_RECOMP
        uint32_t rw = width_, rh = height_;
        if (active_rt_ != 0 && active_rt_ < textures_.size() && textures_[active_rt_].alive) {
            rw = textures_[active_rt_].width;
            rh = textures_[active_rt_].height;
        }
        slot_pass_count_[frame_slot_] = 1u;
        slot_passes_[frame_slot_][0] = GpuPassMeta{active_rt_, rw, rh, 0u, 0u, 0u, 0u};
#endif
        cur_cmdbuf().reportCounter(DkCounter_TimestampPipelineTop, qbase);
    }
#endif
    bind_frame_base_state();
    bind_active_render_target();
    rt_dirty_ = false;
    if (has_custom_vp_) {
        apply_active_viewport_scissor();
    }
}

void Deko3dBackend::flush_cmdbuf_mid_frame() {
    if (!initialized_ || !in_frame_) return;
    ++stat_mid_flush_;
    cur_cmdbuf().tiledCacheOp(DkTiledCacheOp_Flush);
    cur_cmdbuf().barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    queue_.submitCommands(cur_cmdbuf().finishList());
    wait_all_idle();
    cur_cmdbuf().clear();
    slot_epochs_[frame_slot_] = epoch_;
    bind_frame_base_state();
    bind_active_render_target();
    rt_dirty_ = false;
    if (has_custom_vp_) {
        apply_active_viewport_scissor();
    }
}

uint32_t Deko3dBackend::ring_alloc(size_t size) {
    if (size == 0 || size > kDynamicRingSize) return UINT32_MAX;
    uint32_t off = align_up(dynamic_ring_cursors_[frame_slot_], 256u);
    if (off + size > kDynamicRingSize) {
        if (in_frame_) {
            flush_cmdbuf_mid_frame();
        } else {
            wait_all_idle();
        }
        off = 0;
    }
    dynamic_ring_cursors_[frame_slot_] = off + static_cast<uint32_t>(size);
    return off;
}

void Deko3dBackend::upload_texture_to_image(const DkTex& tex, const void* data, size_t size) {
    if (!initialized_ || !data || tex.width == 0 || tex.height == 0) return;
    const bool is_bcn = (tex.fmt == TextureFormat::DXT1 || tex.fmt == TextureFormat::DXT3 || tex.fmt == TextureFormat::DXT5);
    const size_t expected_bytes = is_bcn
        ? (static_cast<size_t>((tex.width + 3u) / 4u) * ((tex.height + 3u) / 4u) * (tex.fmt == TextureFormat::DXT1 ? 8u : 16u))
        : (static_cast<size_t>(tex.width) * tex.height * 4u);
    const size_t base_bytes = std::min(size, expected_bytes);
    if (base_bytes == 0 || base_bytes > kStagingPoolSize) return;
    const uint32_t eff_mips = (!is_bcn && base_bytes == expected_bytes && tex.mip_levels > 1u) ? tex.mip_levels : 1u;

    auto emit_hw_mips = [&](dk::CmdBuf& cb) {
        if (eff_mips <= 1u) return;
        cb.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
        uint32_t pw = tex.width, ph = tex.height;
        for (uint32_t lvl = 1u; lvl < eff_mips; ++lvl) {
            const uint32_t nw = std::max(1u, pw >> 1);
            const uint32_t nh = std::max(1u, ph >> 1);
            dk::ImageView src_view{tex.image};
            src_view.setMipLevels(static_cast<uint8_t>(lvl - 1u), 1u);
            dk::ImageView dst_view{tex.image};
            dst_view.setMipLevels(static_cast<uint8_t>(lvl), 1u);
            cb.blitImage(src_view, DkImageRect{0, 0, 0, pw, ph, 1},
                         dst_view, DkImageRect{0, 0, 0, nw, nh, 1}, DkBlitFlag_FilterLinear);
            cb.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
            pw = nw;
            ph = nh;
        }
    };

    if (in_frame_) {
        uint32_t off = align_up(staging_cursors_[frame_slot_], 256u);
        if (off + base_bytes > kStagingPoolSize) {
            flush_cmdbuf_mid_frame();
            off = 0;
        }
        std::memcpy(static_cast<uint8_t*>(staging_memblocks_[frame_slot_].getCpuAddr()) + off, data, base_bytes);
        staging_cursors_[frame_slot_] = off + static_cast<uint32_t>(base_bytes);
        dk::ImageView view{tex.image};
        view.setMipLevels(0u, 1u);
        const DkCopyBuf src{staging_memblocks_[frame_slot_].getGpuAddr() + off, 0, 0};
        cur_cmdbuf().copyBufferToImage(src, view, DkImageRect{0, 0, 0, tex.width, tex.height, 1});
        if (eff_mips > 1u) {
            emit_hw_mips(cur_cmdbuf());
        } else {
            cur_cmdbuf().barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
        }
        return;
    }

    if (!upload_batch_open_) {
        wait_all_idle();
        upload_cmdbuf_.clear();
        upload_staging_cursor_ = 0;
        upload_batch_open_ = true;
    }
    uint32_t stg_off = align_up(upload_staging_cursor_, 256u);
    if (stg_off + base_bytes > kStagingPoolSize) {
        flush_upload_batch();
        upload_cmdbuf_.clear();
        upload_staging_cursor_ = 0;
        upload_batch_open_ = true;
        stg_off = 0;
    }
    std::memcpy(static_cast<uint8_t*>(staging_memblocks_[0].getCpuAddr()) + stg_off, data, base_bytes);
    upload_staging_cursor_ = stg_off + static_cast<uint32_t>(base_bytes);
    dk::ImageView view{tex.image};
    view.setMipLevels(0u, 1u);
    const DkCopyBuf src{staging_memblocks_[0].getGpuAddr() + stg_off, 0, 0};
    upload_cmdbuf_.copyBufferToImage(src, view, DkImageRect{0, 0, 0, tex.width, tex.height, 1});
    emit_hw_mips(upload_cmdbuf_);
    images_dirty_ = true;
}

void Deko3dBackend::upload_astc_mips_to_image(const DkTex& tex, const void* data, size_t size, uint32_t mip_levels) {
    if (!initialized_ || !data || tex.width == 0 || tex.height == 0) return;
    const uint32_t eff_mips = std::min(std::max(1u, mip_levels), tex.mip_levels);
    const size_t expected = calc_astc4x4_mip_bytes(tex.width, tex.height, eff_mips);
    if (expected == 0 || size < expected) return;

    // Calculate aligned staging total (256-byte aligned per mip for Maxwell DMA safety).
    size_t aligned_total = 0;
    {
        uint32_t lw = tex.width, lh = tex.height;
        for (uint32_t lvl = 0; lvl < eff_mips; ++lvl) {
            aligned_total = align_up(static_cast<uint32_t>(aligned_total), 256u) +
                            calc_astc4x4_level_bytes(lw, lh);
            lw = std::max(1u, lw >> 1u);
            lh = std::max(1u, lh >> 1u);
        }
    }
    if (aligned_total > kStagingPoolSize) return;

    auto emit_mips = [&](dk::CmdBuf& cb, uint8_t* stg_cpu, DkGpuAddr stg_gpu, uint32_t base_off) {
        const auto* src_bytes = static_cast<const uint8_t*>(data);
        size_t src_pos = 0;
        uint32_t dst_off = base_off;
        uint32_t lw = tex.width, lh = tex.height;
        for (uint32_t lvl = 0; lvl < eff_mips; ++lvl) {
            const size_t lvl_bytes = calc_astc4x4_level_bytes(lw, lh);
            dst_off = align_up(dst_off, 256u);
            std::memcpy(stg_cpu + dst_off, src_bytes + src_pos, lvl_bytes);
            dk::ImageView view{tex.image};
            view.setMipLevels(static_cast<uint8_t>(lvl), 1u);
            const DkCopyBuf src{stg_gpu + dst_off, 0, 0};
            cb.copyBufferToImage(src, view, DkImageRect{0, 0, 0, lw, lh, 1});
            src_pos += lvl_bytes;
            dst_off += static_cast<uint32_t>(lvl_bytes);
            lw = std::max(1u, lw >> 1u);
            lh = std::max(1u, lh >> 1u);
        }
        cb.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    };

    if (in_frame_) {
        uint32_t off = align_up(staging_cursors_[frame_slot_], 256u);
        if (off + aligned_total > kStagingPoolSize) {
            flush_cmdbuf_mid_frame();
            off = 0;
        }
        auto* stg_cpu = static_cast<uint8_t*>(staging_memblocks_[frame_slot_].getCpuAddr());
        const DkGpuAddr stg_gpu = staging_memblocks_[frame_slot_].getGpuAddr();
        emit_mips(cur_cmdbuf(), stg_cpu, stg_gpu, off);
        staging_cursors_[frame_slot_] = off + static_cast<uint32_t>(aligned_total);
        return;
    }

    if (!upload_batch_open_) {
        wait_all_idle();
        upload_cmdbuf_.clear();
        upload_staging_cursor_ = 0;
        upload_batch_open_ = true;
    }
    uint32_t stg_off = align_up(upload_staging_cursor_, 256u);
    if (stg_off + aligned_total > kStagingPoolSize) {
        flush_upload_batch();
        upload_cmdbuf_.clear();
        upload_staging_cursor_ = 0;
        upload_batch_open_ = true;
        stg_off = 0;
    }
    auto* stg_cpu = static_cast<uint8_t*>(staging_memblocks_[0].getCpuAddr());
    const DkGpuAddr stg_gpu = staging_memblocks_[0].getGpuAddr();
    emit_mips(upload_cmdbuf_, stg_cpu, stg_gpu, stg_off);
    upload_staging_cursor_ = stg_off + static_cast<uint32_t>(aligned_total);
    images_dirty_ = true;
}

void Deko3dBackend::bind_frame_base_state() {
    auto& cb = cur_cmdbuf();
    cb.bindImageDescriptorSet(desc_memblock_.getGpuAddr(), kMaxTextures);
    cb.bindSamplerDescriptorSet(desc_memblock_.getGpuAddr() + sampler_set_offset_, kMaxSamplers);
    cb.barrier(DkBarrier_None, DkInvalidateFlags_L2Cache);
    cb.setTileSize(64, 64);
    cb.tiledCacheOp(DkTiledCacheOp_Enable);
    vs_ubo_dirty_ = true;
    ps_ubo_dirty_ = true;

    dk::RasterizerState rs;
    rs.setFrontFace(DkFrontFace_CW);
    rs.setCullMode(current_cull_mode_ == 1u ? DkFace_None
                                            : (current_cull_mode_ == 2u ? DkFace_Front : DkFace_Back));
    cb.bindRasterizerState(rs);
    cmd_cull_mode_ = current_cull_mode_;

    dk::ColorWriteState cws;
    cb.bindColorWriteState(cws);

    const bool eff_blend = current_blend_.enabled &&
        !(current_blend_.src_factor == 2u && current_blend_.dst_factor == 1u && current_blend_.op <= 1u);
    dk::ColorState cs;
    cs.setBlendEnable(0, eff_blend);
    cb.bindColorState(cs);
    cmd_blend_enabled_ = eff_blend;
    dk::BlendState bs;
    bs.srcColorBlendFactor = map_d3d_blend(current_blend_.src_factor);
    bs.dstColorBlendFactor = map_d3d_blend(current_blend_.dst_factor);
    bs.srcAlphaBlendFactor = map_d3d_blend(current_blend_.src_factor);
    bs.dstAlphaBlendFactor = map_d3d_blend(current_blend_.dst_factor);
    bs.colorBlendOp = map_d3d_blend_op(current_blend_.op);
    bs.alphaBlendOp = map_d3d_blend_op(current_blend_.op);
    cb.bindBlendStates(0, {bs});
    cmd_blend_ = current_blend_;
    cmd_blend_valid_ = true;

    dk::DepthStencilState ds;
    ds.setDepthTestEnable(current_depth_.test_enabled);
    ds.setDepthWriteEnable(current_depth_.write_enabled);
    ds.setDepthCompareOp(map_d3d_cmp(current_depth_.compare_func));
    cb.bindDepthStencilState(ds);
    cmd_depth_ = current_depth_;
    cmd_depth_valid_ = true;

    cmd_shader_key_ = 0;
    cmd_vtx_layout_ = UINT32_MAX;
    cmd_tex_valid_ = false;
    sync_bound_shaders();
}

void Deko3dBackend::bind_active_render_target() {
    if (!initialized_ || !in_frame_) return;
    auto& cb = cur_cmdbuf();

    auto resolve_shared_depth = [&](uint32_t cw, uint32_t ch) -> const dk::Image* {
        if (active_ds_ == UINT32_MAX) return nullptr;
        if (active_ds_ != 0 && active_ds_ < textures_.size() && textures_[active_ds_].alive &&
            textures_[active_ds_].has_depth) {
            uint32_t dw = 0, dh = 0;
            active_tex_dims(textures_[active_ds_], dw, dh);
            if (dw >= cw && dh >= ch) {
                return &active_depth_image(textures_[active_ds_]);
            }
        }
        return nullptr;
    };

    if (active_rt_ != 0 && active_rt_ < textures_.size() &&
        textures_[active_rt_].alive && textures_[active_rt_].render_target && !textures_[active_rt_].is_depth_only) {
        const DkTex& rt = textures_[active_rt_];
        uint32_t pw = 0, ph = 0;
        active_tex_dims(rt, pw, ph);
        dk::ImageView color_target{active_color_image(rt)};
        const dk::Image* dimg = nullptr;
        if (active_ds_ == UINT32_MAX) {
            dimg = nullptr;
        } else if (const dk::Image* shared = resolve_shared_depth(pw, ph)) {
            dimg = shared;
        } else if (rt.has_depth) {
            dimg = &active_depth_image(rt);
        }
        if (dimg) {
            dk::ImageView depth_target{*dimg};
            cb.bindRenderTargets(&color_target, &depth_target);
        } else {
            cb.bindRenderTargets(&color_target, nullptr);
        }
        const DkViewport vp{0.0f, 0.0f, static_cast<float>(pw), static_cast<float>(ph), 0.0f, 1.0f};
        const DkScissor sc{0, 0, pw, ph};
        cb.setViewports(0, {vp});
        cb.setScissors(0, {sc});
        return;
    }

    dk::ImageView color_target{virtual_fb_};
    const dk::Image* dimg = (active_ds_ == UINT32_MAX) ? nullptr
                                                       : (resolve_shared_depth(out_width_, out_height_) ? resolve_shared_depth(out_width_, out_height_) : &depth_buffer_);
    if (dimg) {
        dk::ImageView depth_target{*dimg};
        cb.bindRenderTargets(&color_target, &depth_target);
    } else {
        cb.bindRenderTargets(&color_target, nullptr);
    }
    const DkViewport vp{0.0f, 0.0f, static_cast<float>(out_width_), static_cast<float>(out_height_), 0.0f, 1.0f};
    const DkScissor sc{0, 0, out_width_, out_height_};
    cb.setViewports(0, {vp});
    cb.setScissors(0, {sc});
}

void Deko3dBackend::apply_active_viewport_scissor() {
    auto& cb = cur_cmdbuf();
    uint32_t log_w = width_, log_h = height_;
    uint32_t phys_w = out_width_, phys_h = out_height_;
    if (active_rt_ != 0 && active_rt_ < textures_.size() &&
        textures_[active_rt_].alive && textures_[active_rt_].render_target && !textures_[active_rt_].is_depth_only) {
        const DkTex& rt = textures_[active_rt_];
        log_w = rt.width;
        log_h = rt.height;
        active_tex_dims(rt, phys_w, phys_h);
    }
    if (has_custom_vp_) {
        const float sx = (log_w > 0u) ? (static_cast<float>(phys_w) / static_cast<float>(log_w)) : 1.0f;
        const float sy = (log_h > 0u) ? (static_cast<float>(phys_h) / static_cast<float>(log_h)) : 1.0f;
        const float vx = current_vp_.x * sx;
        const float vy = current_vp_.y * sy;
        const float vw = current_vp_.width * sx;
        const float vh = current_vp_.height * sy;
        const DkViewport dkvp{vx, vy, vw, vh, current_vp_.min_depth, current_vp_.max_depth};
        const uint32_t sx0 = vx > 0.0f ? static_cast<uint32_t>(vx) : 0u;
        const uint32_t sy0 = vy > 0.0f ? static_cast<uint32_t>(vy) : 0u;
        const uint32_t ex0 = (vx + vw) > 0.0f ? static_cast<uint32_t>(vx + vw + 0.999f) : 0u;
        const uint32_t ey0 = (vy + vh) > 0.0f ? static_cast<uint32_t>(vy + vh + 0.999f) : 0u;
        const uint32_t cx = std::min(sx0, phys_w);
        const uint32_t cy = std::min(sy0, phys_h);
        const uint32_t cw = std::min(ex0 > cx ? (ex0 - cx) : 0u, phys_w - cx);
        const uint32_t ch = std::min(ey0 > cy ? (ey0 - cy) : 0u, phys_h - cy);
        cb.setViewports(0, {dkvp});
        cb.setScissors(0, {DkScissor{cx, cy, cw, ch}});
    } else {
        cb.setViewports(0, {DkViewport{0.0f, 0.0f, static_cast<float>(phys_w), static_cast<float>(phys_h), 0.0f, 1.0f}});
        cb.setScissors(0, {DkScissor{0, 0, phys_w, phys_h}});
    }
}

void Deko3dBackend::flush_render_target() {
    if (!rt_dirty_ || !in_frame_) return;
    rt_dirty_ = false;
    ++stat_rtsw_;
    {
        uint32_t rw = width_, rh = height_;
        if (active_rt_ != 0 && active_rt_ < textures_.size() && textures_[active_rt_].alive) {
            rw = textures_[active_rt_].width;
            rh = textures_[active_rt_].height;
        }
        zweinx::runtime::prof::record_rt_switch(active_rt_, rw, rh, active_ds_, has_custom_vp_);
    }
    cur_cmdbuf().tiledCacheOp(DkTiledCacheOp_Flush);
    cur_cmdbuf().barrier(DkBarrier_Fragments, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
#ifdef ZWEINX_PROFILE_RECOMP
    {
        uint32_t& pcnt = slot_pass_count_[frame_slot_];
        if (pcnt < kMaxGpuPasses) {
            const DkGpuAddr qbase = query_memblock_.getGpuAddr() + frame_slot_ * (kMaxGpuPasses + 2u) * 16u;
            cur_cmdbuf().reportCounter(DkCounter_Timestamp, qbase + pcnt * 16u);
            uint32_t rw = width_, rh = height_;
            if (active_rt_ != 0 && active_rt_ < textures_.size() && textures_[active_rt_].alive) {
                rw = textures_[active_rt_].width;
                rh = textures_[active_rt_].height;
            }
            slot_passes_[frame_slot_][pcnt] = GpuPassMeta{active_rt_, rw, rh, 0u, 0u, 0u, 0u};
            ++pcnt;
        }
    }
#endif
    bind_active_render_target();
    if (has_custom_vp_) {
        apply_active_viewport_scissor();
    }
}

bool Deko3dBackend::init(uint32_t width, uint32_t height) {
    if (initialized_) return true;
    width_ = width;
    height_ = height;
    if (pending_out_w_ == 0 || pending_out_h_ == 0) {
        pending_out_w_ = width_;
        pending_out_h_ = height_;
    }
    out_width_ = std::clamp(pending_out_w_, 1u, width_);
    out_height_ = std::clamp(pending_out_h_, 1u, height_);
    use_scaled_rt_ = (out_width_ < width_ || out_height_ < height_);
#ifdef ZWEINX_ENABLE_DEBUG
    std::printf("[Deko3d] init logical=%ux%u output=%ux%u (scaled_rt=%d) start\n",
                width_, height_, out_width_, out_height_, use_scaled_rt_ ? 1 : 0);
    std::fflush(stdout);
#endif

    device_ = dk::DeviceMaker{}
        .setFlags(DkDeviceFlags_DepthMinusOneToOne | DkDeviceFlags_OriginUpperLeft)
        .create();
    queue_ = dk::QueueMaker{device_}.setFlags(DkQueueFlags_Graphics).create();

    dk::ImageLayout fb_layout;
    dk::ImageLayoutMaker{device_}
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine | DkImageFlags_HwCompression)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(width_, height_)
        .initialize(fb_layout);

    dk::ImageLayout vfb_layout;
    dk::ImageLayoutMaker{device_}
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine | DkImageFlags_HwCompression)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(width_, height_)
        .initialize(vfb_layout);

    dk::ImageLayout depth_layout;
    dk::ImageLayoutMaker{device_}
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_HwCompression)
        .setFormat(DkImageFormat_Z24S8)
        .setDimensions(width_, height_)
        .initialize(depth_layout);

    const uint32_t fb_size = align_up(static_cast<uint32_t>(fb_layout.getSize()), DK_MEMBLOCK_ALIGNMENT);
    const uint32_t vfb_size = align_up(static_cast<uint32_t>(vfb_layout.getSize()), DK_MEMBLOCK_ALIGNMENT);
    const uint32_t depth_size = align_up(static_cast<uint32_t>(depth_layout.getSize()), DK_MEMBLOCK_ALIGNMENT);
    fb_memblock_ = dk::MemBlockMaker{device_, kNumFramebuffers * fb_size + vfb_size + depth_size}
        .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
        .create();

    std::array<DkImage const*, kNumFramebuffers> swap_imgs{};
    for (uint32_t i = 0; i < kNumFramebuffers; ++i) {
        framebuffers_[i].initialize(fb_layout, fb_memblock_, i * fb_size);
        swap_imgs[i] = &framebuffers_[i];
    }
    virtual_fb_.initialize(vfb_layout, fb_memblock_, kNumFramebuffers * fb_size);
    depth_buffer_.initialize(depth_layout, fb_memblock_, kNumFramebuffers * fb_size + vfb_size);

    NWindow* nwin = nwindowGetDefault();
    swapchain_ = dk::SwapchainMaker{device_, nwin, swap_imgs}.create();
    swapchain_.setCrop(0, 0, static_cast<int32_t>(out_width_), static_cast<int32_t>(out_height_));

    tex_memblock_ = dk::MemBlockMaker{device_, kTexPoolSize}
        .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
        .create();
    tex_pool_.reset(kTexPoolSize);

    code_memblock_ = dk::MemBlockMaker{device_, kCodePoolSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code)
        .create();

    const uint32_t img_desc_bytes = align_up(kMaxTextures * sizeof(DkImageDescriptor), DK_SAMPLER_DESCRIPTOR_ALIGNMENT);
    const uint32_t samp_desc_bytes = kMaxSamplers * sizeof(DkSamplerDescriptor);
    sampler_set_offset_ = img_desc_bytes;
    desc_memblock_ = dk::MemBlockMaker{device_, align_up(img_desc_bytes + samp_desc_bytes, DK_MEMBLOCK_ALIGNMENT)}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached)
        .create();

#ifdef ZWEINX_ENABLE_DEBUG
    query_memblock_ = dk::MemBlockMaker{device_, DK_MEMBLOCK_ALIGNMENT}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached)
        .create();
    std::memset(query_memblock_.getCpuAddr(), 0, DK_MEMBLOCK_ALIGNMENT);
#endif

    upload_cmd_memblock_ = dk::MemBlockMaker{device_, kUploadCmdSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();
    upload_cb_ctx_ = CmdBufOverflowCtx{this, -1};
    upload_cmdbuf_ = dk::CmdBufMaker{device_}
        .setUserData(&upload_cb_ctx_)
        .setCbAddMem(&Deko3dBackend::on_cmdbuf_add_mem)
        .create();
    upload_cmdbuf_.addMemory(upload_cmd_memblock_, 0, kUploadCmdSize);

    // GpuCached vertex/index pools exploit Tegra X1 L2 cache; CPU writes set buf_cache_dirty_ to invalidate L2.
    data_memblock_ = dk::MemBlockMaker{device_, kDataPoolSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();
    data_pool_.reset(kDataPoolSize);

    for (uint32_t i = 0; i < kMaxInFlight; ++i) {
        cmdbuf_memblocks_[i] = dk::MemBlockMaker{device_, kCmdBufSize}
            .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
            .create();
        cmdbuf_cb_ctx_[i] = CmdBufOverflowCtx{this, static_cast<int>(i)};
        cmdbufs_[i] = dk::CmdBufMaker{device_}
            .setUserData(&cmdbuf_cb_ctx_[i])
            .setCbAddMem(&Deko3dBackend::on_cmdbuf_add_mem)
            .create();
        cmdbufs_[i].addMemory(cmdbuf_memblocks_[i], 0, kCmdBufSize);

        // Per-slot UBO ring eliminates per-draw pushConstants Maxwell WFI stalls.
        ubo_ring_memblocks_[i] = dk::MemBlockMaker{device_, kUboRingSize}
            .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
            .create();
        ubo_ring_cursors_[i] = 0;

        // GpuUncached dynamic ring avoids per-draw L2 cache invalidation barriers on Tegra X1.
        dynamic_ring_memblocks_[i] = dk::MemBlockMaker{device_, kDynamicRingSize}
            .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached)
            .create();
        staging_memblocks_[i] = dk::MemBlockMaker{device_, kStagingPoolSize}
            .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached)
            .create();
        frame_submitted_[i] = false;
        slot_has_gpu_query_[i] = false;
        slot_epochs_[i] = 0;
        dynamic_ring_cursors_[i] = 0;
        staging_cursors_[i] = 0;
    }

    // 128 samplers: bits0..1=wrapU, bits2..3=wrapV, bit4=pointFilter, bit5=noMip, bit6=noAniso.
    auto map_wrap_bits = [](uint32_t bits) -> DkWrapMode {
        switch (bits & 3u) {
            case 1u: return DkWrapMode_MirroredRepeat;
            case 2u: return DkWrapMode_ClampToEdge;
            case 3u: return DkWrapMode_ClampToBorder;
            default: return DkWrapMode_Repeat;
        }
    };
    auto* samp_descs = reinterpret_cast<dk::SamplerDescriptor*>(
        static_cast<uint8_t*>(desc_memblock_.getCpuAddr()) + sampler_set_offset_);
    for (uint32_t si = 0; si < kMaxSamplers; ++si) {
        dk::Sampler s;
        const bool point_filter = (si & 16u) != 0u;
        const DkFilter flt = point_filter ? DkFilter_Nearest : DkFilter_Linear;
        const bool no_mip = (si & 32u) != 0u;
        const bool no_aniso = (si & 64u) != 0u;
        const Deko3dSamplerPolicy sp = compute_deko3d_sampler_policy(point_filter, no_mip, no_aniso);
        const DkMipFilter mflt = sp.linear_mip ? DkMipFilter_Linear
                                               : (sp.nearest_mip ? DkMipFilter_Nearest : DkMipFilter_None);
        s.setFilter(flt, flt, mflt);
        s.setLodBias(sp.lod_bias);
        s.setMaxAnisotropy(sp.max_anisotropy);
        s.setWrapMode(map_wrap_bits(si & 3u),
                      map_wrap_bits((si >> 2) & 3u),
                      DkWrapMode_Repeat);
        samp_descs[si].initialize(s);
    }

    initialized_ = true;
    mark_all_consts_dirty();

    // Clear persistent virtual backbuffer once before first frame.
    upload_cmdbuf_.clear();
    dk::ImageView vfb_view{virtual_fb_};
    dk::ImageView db_view{depth_buffer_};
    upload_cmdbuf_.bindRenderTargets(&vfb_view, &db_view);
    upload_cmdbuf_.setViewports(0, {DkViewport{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f}});
    upload_cmdbuf_.setScissors(0, {DkScissor{0, 0, width_, height_}});
    upload_cmdbuf_.clearColor(0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
    upload_cmdbuf_.clearDepthStencil(true, 1.0f, 0xffu, 0u);
    upload_cmdbuf_.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    queue_.submitCommands(upload_cmdbuf_.finishList());
    queue_.waitIdle();
    reset_cmdbuf_if_overflowed(-1);

    // 1x1 opaque white fallback texture at image descriptor slot 0.
    dk::ImageLayout white_layout;
    dk::ImageLayoutMaker{device_}
        .setFlags(DkImageFlags_Usage2DEngine)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(1, 1)
        .initialize(white_layout);
    const uint32_t white_off = tex_pool_.alloc(static_cast<uint32_t>(white_layout.getSize()),
                                               static_cast<uint32_t>(white_layout.getAlignment()));
    white_image_.initialize(white_layout, tex_memblock_, white_off);
    auto* img_descs = reinterpret_cast<dk::ImageDescriptor*>(desc_memblock_.getCpuAddr());
    img_descs[0].initialize(dk::ImageView{white_image_});
    const uint32_t white_px = 0xffffffffu;
    std::memcpy(staging_memblocks_[0].getCpuAddr(), &white_px, 4u);
    upload_cmdbuf_.clear();
    upload_cmdbuf_.copyBufferToImage(DkCopyBuf{staging_memblocks_[0].getGpuAddr(), 0, 0},
                                     dk::ImageView{white_image_}, DkImageRect{0, 0, 0, 1, 1, 1});
    upload_cmdbuf_.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    queue_.submitCommands(upload_cmdbuf_.finishList());
    queue_.waitIdle();
    reset_cmdbuf_if_overflowed(-1);

    // Load precompiled default UI/2D shaders from romfs or SD.
    const bool vs_ok = load_dksh_file("romfs:/shaders/default_ui_vsh.dksh", default_vs_) ||
                       load_dksh_file("sdmc:/switch/ZweiNX/shaders/default_ui_vsh.dksh", default_vs_);
    const bool fs_ok = load_dksh_file("romfs:/shaders/default_ui_fsh.dksh", default_fs_) ||
                       load_dksh_file("sdmc:/switch/ZweiNX/shaders/default_ui_fsh.dksh", default_fs_);
    default_ui_opaque_loaded_ = load_dksh_file("romfs:/shaders/default_ui_opaque_fsh.dksh", default_ui_opaque_fs_) ||
                                load_dksh_file("sdmc:/switch/ZweiNX/shaders/default_ui_opaque_fsh.dksh", default_ui_opaque_fs_);
    default_ui_fast_opaque_loaded_ = load_dksh_file("romfs:/shaders/default_ui_fast_opaque_fsh.dksh", default_ui_fast_opaque_fs_) ||
                                     load_dksh_file("sdmc:/switch/ZweiNX/shaders/default_ui_fast_opaque_fsh.dksh", default_ui_fast_opaque_fs_);
    default_ui_fast_cutout_loaded_ = load_dksh_file("romfs:/shaders/default_ui_fast_cutout_fsh.dksh", default_ui_fast_cutout_fs_) ||
                                     load_dksh_file("sdmc:/switch/ZweiNX/shaders/default_ui_fast_cutout_fsh.dksh", default_ui_fast_cutout_fs_);
    mesh_ff_loaded_ = load_dksh_file("romfs:/shaders/mesh_ff_fsh.dksh", mesh_ff_fs_) ||
                      load_dksh_file("sdmc:/switch/ZweiNX/shaders/mesh_ff_fsh.dksh", mesh_ff_fs_);
    mesh_ff_opaque_loaded_ = load_dksh_file("romfs:/shaders/mesh_ff_opaque_fsh.dksh", mesh_ff_opaque_fs_) ||
                             load_dksh_file("sdmc:/switch/ZweiNX/shaders/mesh_ff_opaque_fsh.dksh", mesh_ff_opaque_fs_);
    mesh_ff_fast_opaque_loaded_ = load_dksh_file("romfs:/shaders/mesh_ff_fast_opaque_fsh.dksh", mesh_ff_fast_opaque_fs_) ||
                                  load_dksh_file("sdmc:/switch/ZweiNX/shaders/mesh_ff_fast_opaque_fsh.dksh", mesh_ff_fast_opaque_fs_);
    mesh_ff_fast_fog_opaque_loaded_ = load_dksh_file("romfs:/shaders/mesh_ff_fast_fog_opaque_fsh.dksh", mesh_ff_fast_fog_opaque_fs_) ||
                                      load_dksh_file("sdmc:/switch/ZweiNX/shaders/mesh_ff_fast_fog_opaque_fsh.dksh", mesh_ff_fast_fog_opaque_fs_);
    mesh_ff_fast_spec_opaque_loaded_ = load_dksh_file("romfs:/shaders/mesh_ff_fast_spec_opaque_fsh.dksh", mesh_ff_fast_spec_opaque_fs_) ||
                                       load_dksh_file("sdmc:/switch/ZweiNX/shaders/mesh_ff_fast_spec_opaque_fsh.dksh", mesh_ff_fast_spec_opaque_fs_);
    mesh_ff_fast_specfog_opaque_loaded_ = load_dksh_file("romfs:/shaders/mesh_ff_fast_specfog_opaque_fsh.dksh", mesh_ff_fast_specfog_opaque_fs_) ||
                                          load_dksh_file("sdmc:/switch/ZweiNX/shaders/mesh_ff_fast_specfog_opaque_fsh.dksh", mesh_ff_fast_specfog_opaque_fs_);
    mesh_ff_fast_cutout_loaded_ = load_dksh_file("romfs:/shaders/mesh_ff_fast_cutout_fsh.dksh", mesh_ff_fast_cutout_fs_) ||
                                  load_dksh_file("sdmc:/switch/ZweiNX/shaders/mesh_ff_fast_cutout_fsh.dksh", mesh_ff_fast_cutout_fs_);
    quad_4uv_loaded_ = load_dksh_file("romfs:/shaders/quad_4uv_vsh.dksh", quad_4uv_vs_) ||
                       load_dksh_file("sdmc:/switch/ZweiNX/shaders/quad_4uv_vsh.dksh", quad_4uv_vs_);
    default_shaders_loaded_ = vs_ok && fs_ok;

    buffers_.clear();
    buffers_.emplace_back(); // slot 0 sentinel
    free_buf_handles_.clear();
    textures_.clear();
    textures_.emplace_back(); // slot 0 sentinel
    free_tex_handles_.clear();
    shader_loaded_.fill(false);
    shader_opaque_loaded_.fill(false);
    draw_v2_alpha_cache_.clear();

    // Preload all 73 extracted game shaders before the first GPU submission so code_memblock_ stays coherent.
    uint32_t preloaded = 0;
    for (size_t i = 0; i < zweinx::shaders::kEmbeddedShaderCount; ++i) {
        const auto& e = zweinx::shaders::kEmbeddedShaders[i];
        const char* suffix = e.is_vert ? "_vsh.dksh" : "_fsh.dksh";
        dk::Shader sh{};
        const std::string p1 = std::string("romfs:/shaders/") + e.stem + suffix;
        const std::string p2 = std::string("sdmc:/switch/ZweiNX/shaders/") + e.stem + suffix;
        if (e.id < loaded_shaders_.size() && (load_dksh_file(p1, sh) || load_dksh_file(p2, sh))) {
            loaded_shaders_[e.id] = sh;
            shader_loaded_[e.id] = true;
            ++preloaded;
        }
        if (!e.is_vert && e.id < loaded_shaders_opaque_.size()) {
            dk::Shader osh{};
            const std::string op1 = std::string("romfs:/shaders/") + e.stem + "_opaque_fsh.dksh";
            const std::string op2 = std::string("sdmc:/switch/ZweiNX/shaders/") + e.stem + "_opaque_fsh.dksh";
            if (load_dksh_file(op1, osh) || load_dksh_file(op2, osh)) {
                loaded_shaders_opaque_[e.id] = osh;
                shader_opaque_loaded_[e.id] = true;
            }
        }
    }
    stat_window_tick_ = armGetSystemTick();
    stat_frames_ = stat_draws_ = stat_rtsw_ = stat_tex_up_ = stat_read_tex_ = stat_mid_flush_ = 0;
    stat_self_copy_ = stat_gpu_frames_ = stat_tris_ = 0;
#ifdef ZWEINX_PROFILE_RECOMP
    stat_opaque_draws_ = 0;
    stat_af5_blend_ = stat_af5_arefhi_ = stat_af5_textrans_ = 0;
    stat_zw0_ = stat_bl_noop_ = stat_fast_sh_ = 0;
    std::memset(stat_afunc_hist_, 0, sizeof(stat_afunc_hist_));
    std::memset(stat_cull_hist_, 0, sizeof(stat_cull_hist_));
    last_pass_count_ = 0;
    slot_pass_count_.fill(0);
#endif
    stat_buf_bytes_ = 0;
    stat_gpu_ns_ = 0;
    stat_wait_fence_ns_ = stat_wait_acq_ns_ = 0;
    stat_d3d9_ns_ = 0;
    self_copy_off_ = self_copy_size_ = self_copy_w_ = self_copy_h_ = self_copy_desc_slot_ = 0;
    self_copy_opaque_ = false;
    rt_dirty_ = false;
#ifdef ZWEINX_ENABLE_DEBUG
    std::printf("[Deko3d] init complete | vs_ok=%d fs_ok=%d mesh_ff=%d opaque=%d/%d quad4uv=%d preloaded=%u/%zu\n",
                vs_ok ? 1 : 0, fs_ok ? 1 : 0, mesh_ff_loaded_ ? 1 : 0,
                mesh_ff_opaque_loaded_ ? 1 : 0, default_ui_opaque_loaded_ ? 1 : 0,
                quad_4uv_loaded_ ? 1 : 0, preloaded, zweinx::shaders::kEmbeddedShaderCount);
    std::fflush(stdout);
#else
    (void)vs_ok;
    (void)fs_ok;
    (void)preloaded;
#endif

    return true;
}

void Deko3dBackend::shutdown() {
    if (!initialized_) return;
    flush_upload_batch();
    queue_.waitIdle();
    swapchain_.destroy();
    upload_cmdbuf_.destroy();
    upload_cmd_overflow_.clear();
    for (uint32_t i = 0; i < kMaxInFlight; ++i) {
        cmdbufs_[i].destroy();
        cmdbuf_overflow_[i].clear();
        staging_memblocks_[i].destroy();
        dynamic_ring_memblocks_[i].destroy();
        ubo_ring_memblocks_[i].destroy();
        cmdbuf_memblocks_[i].destroy();
    }
    data_memblock_.destroy();
    upload_cmd_memblock_.destroy();
#ifdef ZWEINX_ENABLE_DEBUG
    query_memblock_.destroy();
#endif
    desc_memblock_.destroy();
    code_memblock_.destroy();
    tex_memblock_.destroy();
    fb_memblock_.destroy();
    queue_.destroy();
    device_.destroy();
    buffers_.clear();
    textures_.clear();
    self_copy_off_ = self_copy_size_ = self_copy_w_ = self_copy_h_ = self_copy_desc_slot_ = 0;
    self_copy_opaque_ = false;
    initialized_ = false;
    in_frame_ = false;
    rt_dirty_ = false;
}

void Deko3dBackend::begin_frame() {
    if (!initialized_) return;
    if (!in_frame_) {
        ensure_in_frame();
        return;
    }
    flush_render_target();
}

void Deko3dBackend::end_frame_and_present() {
    if (!initialized_) return;
    ensure_in_frame();
    auto& cb = cur_cmdbuf();
    cb.tiledCacheOp(DkTiledCacheOp_Flush);
    cb.barrier(DkBarrier_Fragments, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
#ifdef ZWEINX_ENABLE_DEBUG
    const uint64_t acq_t0 = armGetSystemTick();
#endif
    const int swap_slot = queue_.acquireImage(swapchain_);
#ifdef ZWEINX_ENABLE_DEBUG
    stat_wait_acq_ns_ += armTicksToNs(armGetSystemTick() - acq_t0);
#endif
    const DkImageRect out_rect{0, 0, 0, out_width_, out_height_, 1};
    cb.copyImage(dk::ImageView{virtual_fb_}, out_rect, dk::ImageView{framebuffers_[swap_slot]}, out_rect);
    cb.barrier(DkBarrier_Full, DkInvalidateFlags_L2Cache);
#ifdef ZWEINX_ENABLE_DEBUG
    {
        const DkGpuAddr qbase = query_memblock_.getGpuAddr() + frame_slot_ * (kMaxGpuPasses + 2u) * 16u;
#ifdef ZWEINX_PROFILE_RECOMP
        const uint32_t pcnt = slot_pass_count_[frame_slot_];
        if (pcnt > 0u && pcnt <= kMaxGpuPasses) {
            cb.reportCounter(DkCounter_Timestamp, qbase + pcnt * 16u);
            slot_has_gpu_query_[frame_slot_] = true;
        }
#else
        cb.reportCounter(DkCounter_Timestamp, qbase + 16u);
        slot_has_gpu_query_[frame_slot_] = true;
#endif
    }
#endif
    cb.signalFence(frame_fences_[frame_slot_], false);
    queue_.submitCommands(cb.finishList());
    queue_.presentImage(swapchain_, swap_slot);
    frame_submitted_[frame_slot_] = true;
    slot_epochs_[frame_slot_] = epoch_;
    ++epoch_;
    in_frame_ = false;
    rt_dirty_ = false;
    frame_slot_ = (frame_slot_ + 1u) % kMaxInFlight;

#ifdef ZWEINX_ENABLE_DEBUG
    static uint32_t s_present_log = 0;
    ++s_present_log;
    ++stat_frames_;
    const bool do_log = (s_present_log <= 3u || (s_present_log % 300u) == 0u);
    if (do_log) {
        const uint64_t now_tick = armGetSystemTick();
        const double elapsed_ms = static_cast<double>(armTicksToNs(now_tick - stat_window_tick_)) * 1e-6;
        const double elapsed_s = elapsed_ms * 1e-3;
        const double fps = (elapsed_s > 0.001) ? (static_cast<double>(stat_frames_) / elapsed_s) : 0.0;
        const uint32_t fdiv = std::max(stat_frames_, 1u);
        const double wait_f_ms = (static_cast<double>(stat_wait_fence_ns_) * 1e-6) / static_cast<double>(fdiv);
        const double wait_a_ms = (static_cast<double>(stat_wait_acq_ns_) * 1e-6) / static_cast<double>(fdiv);
        const double wait_ms = wait_f_ms + wait_a_ms;
        const double d3d9_ms = (static_cast<double>(stat_d3d9_ns_) * 1e-6) / static_cast<double>(fdiv);
        const double total_ms = elapsed_ms / static_cast<double>(fdiv);
        const double cpu_ms = std::max(0.0, total_ms - wait_ms);
        const double gpu_ms = (stat_gpu_frames_ > 0u)
                                  ? ((static_cast<double>(stat_gpu_ns_) * 1e-6) / static_cast<double>(stat_gpu_frames_))
                                  : 0.0;
        char perf_line[384];
        std::snprintf(perf_line, sizeof(perf_line),
                      "[Deko3d] frame #%u out=%ux%u | fps=%.1f (cpu=%.1fms gpu=%.1fms d3d9=%.1fms waitF=%.1fms waitA=%.1fms) | draws/f=%u tris/f=%u | selfCopy/f=%u | rtsw/f=%u | bufKB/f=%llu | texUp/f=%u | midFlush=%u | texPool=%u MiB | dataPool=%u MiB",
                      s_present_log, out_width_, out_height_, fps, cpu_ms, gpu_ms, d3d9_ms, wait_f_ms, wait_a_ms,
                      stat_draws_ / fdiv,
                      stat_tris_ / fdiv,
                      stat_self_copy_ / fdiv,
                      stat_rtsw_ / fdiv,
                      static_cast<unsigned long long>((stat_buf_bytes_ / fdiv) / 1024ull),
                      stat_tex_up_ / fdiv,
                      stat_mid_flush_,
                      tex_pool_.used_bytes / (1024u * 1024u),
                      data_pool_.used_bytes / (1024u * 1024u));
        std::printf("%s\n", perf_line);
        if (std::FILE* pfp = std::fopen("sdmc:/switch/ZweiNX/perf.log", s_present_log == 1u ? "w" : "a")) {
            std::fputs(perf_line, pfp);
            std::fputc('\n', pfp);
            std::fclose(pfp);
        }
#ifdef ZWEINX_PROFILE_RECOMP
        if (last_pass_count_ > 0u) {
            std::printf("[GPU-PASS] opq=%u af0=%u af5=%u(bl=%u ar=%u tt=%u zw0=%u bn=%u fast=%u c=%u/%u/%u) |",
                        stat_opaque_draws_ / fdiv,
                        stat_afunc_hist_[0] / fdiv, stat_afunc_hist_[5] / fdiv,
                        stat_af5_blend_ / fdiv, stat_af5_arefhi_ / fdiv, stat_af5_textrans_ / fdiv,
                        stat_zw0_ / fdiv, stat_bl_noop_ / fdiv, stat_fast_sh_ / fdiv,
                        stat_cull_hist_[1] / fdiv, stat_cull_hist_[2] / fdiv, stat_cull_hist_[3] / fdiv);
            for (uint32_t p = 0; p < last_pass_count_; ++p) {
                const auto& m = last_passes_[p];
                if (last_pass_ms_[p] >= 1.5) {
                    std::printf(" [%u:rt=%u(%ux%u vp=%ux%u) d=%u tri=%u %.2fms(nf=%u cut=%u zw0=%u ps=%u m2=%u)]",
                                p, m.rt, m.rw, m.rh, m.vpw, m.vph, m.draws, m.tris, last_pass_ms_[p],
                                m.non_fast, m.cutout, m.zw0, m.custom_ps, m.multi_tex);
                } else {
                    std::printf(" [%u:rt=%u(%ux%u vp=%ux%u) d=%u tri=%u %.2fms]",
                                p, m.rt, m.rw, m.rh, m.vpw, m.vph, m.draws, m.tris, last_pass_ms_[p]);
                }
            }
            std::printf("\n");
        }
#endif
        std::fflush(stdout);
        stat_window_tick_ = now_tick;
        stat_frames_ = stat_draws_ = stat_tris_ = stat_self_copy_ = stat_rtsw_ = stat_tex_up_ = stat_read_tex_ = stat_mid_flush_ = stat_gpu_frames_ = 0;
#ifdef ZWEINX_PROFILE_RECOMP
        stat_opaque_draws_ = 0;
        stat_af5_blend_ = stat_af5_arefhi_ = stat_af5_textrans_ = 0;
        stat_zw0_ = stat_bl_noop_ = stat_fast_sh_ = 0;
        std::memset(stat_afunc_hist_, 0, sizeof(stat_afunc_hist_));
        std::memset(stat_cull_hist_, 0, sizeof(stat_cull_hist_));
#endif
        stat_buf_bytes_ = 0;
        stat_gpu_ns_ = 0;
        stat_wait_fence_ns_ = stat_wait_acq_ns_ = 0;
        stat_d3d9_ns_ = 0;
    }
#endif
}

void Deko3dBackend::set_viewport(const Viewport& vp) {
    current_vp_ = vp;
    has_custom_vp_ = true;
    if (!initialized_ || !in_frame_ || rt_dirty_) return;
    apply_active_viewport_scissor();
}

void Deko3dBackend::clear(uint32_t flags, uint32_t argb, float depth, uint8_t stencil) {
    if (!initialized_) return;
    ensure_in_frame();
    flush_render_target();
    bool clamped_rt_clear = false;
    uint32_t full_rw = out_width_, full_rh = out_height_;
    if (!has_custom_vp_ && active_rt_ != 0 && active_rt_ < textures_.size() && textures_[active_rt_].alive &&
        textures_[active_rt_].width > width_ && textures_[active_rt_].height > height_) {
        const DkTex& rt = textures_[active_rt_];
        active_tex_dims(rt, full_rw, full_rh);
        const uint32_t cw = std::min(full_rw, static_cast<uint32_t>(
            (static_cast<uint64_t>(width_) * full_rw + rt.width - 1u) / rt.width));
        const uint32_t ch = std::min(full_rh, static_cast<uint32_t>(
            (static_cast<uint64_t>(height_) * full_rh + rt.height - 1u) / rt.height));
        cur_cmdbuf().setScissors(0, {DkScissor{0, 0, cw, ch}});
        clamped_rt_clear = true;
    }
    if (flags & 1u) {
        const float r = static_cast<float>((argb >> 16) & 0xffu) / 255.0f;
        const float g = static_cast<float>((argb >> 8) & 0xffu) / 255.0f;
        const float b = static_cast<float>(argb & 0xffu) / 255.0f;
        const float a = static_cast<float>((argb >> 24) & 0xffu) / 255.0f;
        cur_cmdbuf().clearColor(0, DkColorMask_RGBA, r, g, b, a);
    }
    if (flags & 6u) {
        cur_cmdbuf().clearDepthStencil((flags & 2u) != 0, depth, (flags & 4u) ? 0xffu : 0u, stencil);
    }
    if (clamped_rt_clear) {
        cur_cmdbuf().setScissors(0, {DkScissor{0, 0, full_rw, full_rh}});
    }
}

BufferHandle Deko3dBackend::create_buffer(size_t size, bool dynamic, bool is_index) {
    auto alloc_handle = [&]() -> uint32_t {
        if (!free_buf_handles_.empty()) {
            const uint32_t h = free_buf_handles_.back();
            free_buf_handles_.pop_back();
            return h;
        }
        const uint32_t h = static_cast<uint32_t>(buffers_.size());
        buffers_.emplace_back();
        return h;
    };
    if (dynamic) {
        const uint32_t h = alloc_handle();
        DkBuf& b = buffers_[h];
        b = DkBuf{};
        b.alive = true;
        b.size = size;
        b.dynamic = true;
        b.is_index = is_index;
        return h;
    }
    uint32_t off = data_pool_.alloc(static_cast<uint32_t>(size), 256u);
    if (off == UINT32_MAX) {
        reclaim_gpu_resources();
        off = data_pool_.alloc(static_cast<uint32_t>(size), 256u);
        if (off == UINT32_MAX) return 0;
    }
    const uint32_t h = alloc_handle();
    DkBuf& b = buffers_[h];
    b = DkBuf{};
    b.alive = true;
    b.offset = off;
    b.size = size;
    b.is_index = is_index;
    b.active_offset = off;
    b.active_size = size;
    b.content_gen = ++next_buf_gen_;
    return h;
}

void Deko3dBackend::update_buffer(BufferHandle h, size_t offset, const void* data, size_t size) {
    if (h == 0 || h >= buffers_.size() || !buffers_[h].alive || !data || size == 0) return;
    DkBuf& b = buffers_[h];
    stat_buf_bytes_ += size;
    b.content_gen = ++next_buf_gen_;
    if (b.dynamic) {
        // Check SimpleVert (52B, alpha@32) or Quad4Uv (76B, alpha@24) diffuse alpha in L1 cache before copying to uncached ring.
        if (!b.is_index && size <= 8192u && ((size % 52u == 0u) || (size % 76u == 0u))) {
            const uint32_t vstride = (size % 52u == 0u) ? 52u : 76u;
            const size_t alpha_off = (vstride == 52u) ? 32u : 24u;
            const auto* cpu_bytes = static_cast<const uint8_t*>(data);
            bool all_one = true;
            for (size_t pos = alpha_off; pos + 4u <= size; pos += vstride) {
                float a = 0.0f;
                std::memcpy(&a, cpu_bytes + pos, 4u);
                if (!(a >= 0.996f)) {
                    all_one = false;
                    break;
                }
            }
            b.all_v2_alpha_one = all_one;
            b.v2_alpha_stride = vstride;
            b.v2_alpha_scanned = true;
        } else {
            b.v2_alpha_scanned = false;
            b.all_v2_alpha_one = false;
        }
        ensure_in_frame();
        const uint32_t off = ring_alloc(size);
        if (off == UINT32_MAX) return;
        auto* ring_cpu = static_cast<uint8_t*>(dynamic_ring_memblocks_[frame_slot_].getCpuAddr());
        std::memcpy(ring_cpu + off, data, size);
        b.active_offset = off;
        b.active_size = size;
        b.active_ring_slot = frame_slot_;
        return;
    }
    if (offset + size > b.size) return;
    const bool full_replace = (offset == 0u && size == b.size);
    if (full_replace && !b.is_index && size >= 48u && (size % 112u == 0u)) {
        const auto* cpu_bytes = static_cast<const uint8_t*>(data);
        const size_t vcnt = size / 112u;
        bool all_one = true;
        b.v2_alpha_flags.resize(vcnt);
        for (size_t vi = 0; vi < vcnt; ++vi) {
            float a = 0.0f;
            std::memcpy(&a, cpu_bytes + vi * 112u + 44u, 4u);
            const uint8_t ok = (a >= 0.996f) ? 1u : 0u;
            b.v2_alpha_flags[vi] = ok;
            if (!ok) all_one = false;
        }
        if (all_one) {
            b.v2_alpha_flags.clear();
            b.v2_alpha_flags.shrink_to_fit();
        }
        b.all_v2_alpha_one = all_one;
        b.v2_alpha_stride = 112u;
        b.v2_alpha_scanned = true;
    } else {
        b.v2_alpha_scanned = false;
        b.all_v2_alpha_one = false;
        b.v2_alpha_flags.clear();
    }
    const bool need_rename = (b.used_epoch > completed_epoch_) || (b.active_in_ring && b.active_ring_slot != frame_slot_);
    if (need_rename) {
        if (b.shadow.size() != b.size) {
            b.shadow.resize(b.size);
            if (!full_replace) {
                if (b.active_in_ring) {
                    std::memcpy(b.shadow.data(),
                                static_cast<const uint8_t*>(dynamic_ring_memblocks_[b.active_ring_slot].getCpuAddr()) + b.active_offset,
                                b.size);
                } else {
                    std::memcpy(b.shadow.data(),
                                static_cast<const uint8_t*>(data_memblock_.getCpuAddr()) + b.offset,
                                b.size);
                }
            }
        }
        std::memcpy(b.shadow.data() + offset, data, size);
        ensure_in_frame();
        const uint32_t off = ring_alloc(b.size);
        if (off != UINT32_MAX) {
            auto* ring_cpu = static_cast<uint8_t*>(dynamic_ring_memblocks_[frame_slot_].getCpuAddr());
            std::memcpy(ring_cpu + off, full_replace ? data : b.shadow.data(), b.size);
            if (!b.active_in_ring || b.active_ring_slot != frame_slot_) {
                slot_renamed_[frame_slot_].push_back(h);
            }
            b.active_in_ring = true;
            b.active_ring_slot = frame_slot_;
            b.active_offset = off;
            b.used_epoch = 0;
            return;
        }
    }
    if (b.active_in_ring && b.active_ring_slot == frame_slot_) {
        if (!b.shadow.empty()) std::memcpy(b.shadow.data() + offset, data, size);
        auto* ring_cpu = static_cast<uint8_t*>(dynamic_ring_memblocks_[frame_slot_].getCpuAddr());
        std::memcpy(ring_cpu + b.active_offset + offset, data, size);
    } else {
        b.active_in_ring = false;
        if (!b.shadow.empty()) {
            b.shadow.clear();
            b.shadow.shrink_to_fit();
        }
        std::memcpy(static_cast<uint8_t*>(data_memblock_.getCpuAddr()) + b.offset + offset, data, size);
        buf_cache_dirty_ = true;
    }
}

void Deko3dBackend::destroy_buffer(BufferHandle h) {
    if (h == 0 || h >= buffers_.size() || !buffers_[h].alive) return;
    DkBuf& b = buffers_[h];
    if (!b.dynamic && b.size > 0) {
        RetiredResource r{};
        r.is_tex = false;
        r.off0 = b.offset;
        r.sz0 = static_cast<uint32_t>(b.size);
        retire_or_free(r);
    }
    b.v2_alpha_flags.clear();
    b.v2_alpha_flags.shrink_to_fit();
    b.shadow.clear();
    b.shadow.shrink_to_fit();
    b.alive = false;
    free_buf_handles_.push_back(h);
}

TextureHandle Deko3dBackend::create_texture(uint32_t width, uint32_t height, TextureFormat fmt, bool render_target) {
    return create_texture_impl(width, height, 0u, fmt, render_target, fmt == TextureFormat::RGBX8);
}

TextureHandle Deko3dBackend::create_texture_mips(uint32_t width, uint32_t height, uint32_t mip_levels,
                                                 TextureFormat fmt, bool opaque_alpha) {
    return create_texture_impl(width, height, mip_levels, fmt, false, opaque_alpha || fmt == TextureFormat::RGBX8);
}

TextureHandle Deko3dBackend::create_texture_impl(uint32_t width, uint32_t height, uint32_t req_mips,
                                                 TextureFormat fmt, bool render_target, bool opaque_alpha) {
    if (!initialized_ || width == 0 || height == 0) return 0;

    auto alloc_tex_handle = [&]() -> uint32_t {
        if (!free_tex_handles_.empty()) {
            const uint32_t h = free_tex_handles_.back();
            free_tex_handles_.pop_back();
            return h;
        }
        const uint32_t h = static_cast<uint32_t>(textures_.size());
        textures_.emplace_back();
        return h;
    };

    if (fmt == TextureFormat::D24S8) {
        dk::ImageLayout dlayout;
        dk::ImageLayoutMaker{device_}
            .setFlags(DkImageFlags_UsageRender | DkImageFlags_HwCompression)
            .setFormat(DkImageFormat_Z24S8)
            .setDimensions(width, height)
            .initialize(dlayout);
        const uint32_t dalign = std::max<uint32_t>(static_cast<uint32_t>(dlayout.getAlignment()), 256u);
        const uint32_t dsz = static_cast<uint32_t>(dlayout.getSize());
        uint32_t doff = tex_pool_.alloc(dsz, dalign);
        if (doff == UINT32_MAX) {
            reclaim_gpu_resources();
            doff = tex_pool_.alloc(dsz, dalign);
            if (doff == UINT32_MAX) return 0;
        }
        DkTex tex{};
        tex.alive = true;
        tex.depth_image.initialize(dlayout, tex_memblock_, doff);
        tex.depth_off = doff;
        tex.depth_size = dsz;
        tex.width = width;
        tex.height = height;
        tex.render_target = true;
        tex.has_depth = true;
        tex.is_depth_only = true;
        if (width >= width_ && height >= height_) {
            const uint32_t sw = std::max(1u, static_cast<uint32_t>((static_cast<uint64_t>(width) * 2u + 2u) / 3u));
            const uint32_t sh = std::max(1u, static_cast<uint32_t>((static_cast<uint64_t>(height) * 2u + 2u) / 3u));
            dk::ImageLayout sdlayout;
            dk::ImageLayoutMaker{device_}
                .setFlags(DkImageFlags_UsageRender | DkImageFlags_HwCompression)
                .setFormat(DkImageFormat_Z24S8)
                .setDimensions(sw, sh)
                .initialize(sdlayout);
            const uint32_t sdalign = std::max<uint32_t>(static_cast<uint32_t>(sdlayout.getAlignment()), 256u);
            const uint32_t sdsz = static_cast<uint32_t>(sdlayout.getSize());
            uint32_t sdoff = tex_pool_.alloc(sdsz, sdalign);
            if (sdoff == UINT32_MAX) {
                reclaim_gpu_resources();
                sdoff = tex_pool_.alloc(sdsz, sdalign);
            }
            if (sdoff != UINT32_MAX) {
                tex.scaled_depth_image.initialize(sdlayout, tex_memblock_, sdoff);
                tex.scaled_depth_off = sdoff;
                tex.scaled_depth_size = sdsz;
                tex.scaled_w = sw;
                tex.scaled_h = sh;
                tex.has_scaled = true;
                tex.has_scaled_depth = true;
            }
        }
        auto clear_depth_img = [](dk::CmdBuf& cmd, const dk::Image& img, uint32_t w, uint32_t h) {
            dk::ImageView dv{img};
            cmd.bindRenderTargets({}, &dv);
            cmd.setViewports(0, {DkViewport{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f}});
            cmd.setScissors(0, {DkScissor{0, 0, w, h}});
            cmd.clearDepthStencil(true, 1.0f, 0xffu, 0u);
        };
        if (in_frame_) {
            auto& cb = cur_cmdbuf();
            cb.tiledCacheOp(DkTiledCacheOp_Flush);
            clear_depth_img(cb, tex.depth_image, width, height);
            if (tex.has_scaled_depth) clear_depth_img(cb, tex.scaled_depth_image, tex.scaled_w, tex.scaled_h);
            cb.tiledCacheOp(DkTiledCacheOp_Flush);
            cb.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
            rt_dirty_ = true;
        } else {
            wait_all_idle();
            upload_cmdbuf_.clear();
            clear_depth_img(upload_cmdbuf_, tex.depth_image, width, height);
            if (tex.has_scaled_depth) clear_depth_img(upload_cmdbuf_, tex.scaled_depth_image, tex.scaled_w, tex.scaled_h);
            upload_cmdbuf_.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
            queue_.submitCommands(upload_cmdbuf_.finishList());
            queue_.waitIdle();
            reset_cmdbuf_if_overflowed(-1);
        }
        const uint32_t h = alloc_tex_handle();
        textures_[h] = tex;
        return h;
    }

    auto alloc_desc_slot = [&]() -> uint32_t {
        if (!free_desc_slots_.empty()) {
            const uint32_t s = free_desc_slots_.back();
            free_desc_slots_.pop_back();
            return s;
        }
        if (next_desc_slot_ < kMaxTextures) return next_desc_slot_++;
        return 0;
    };

    uint32_t dslot = alloc_desc_slot();
    if (dslot == 0) {
        reclaim_gpu_resources();
        dslot = alloc_desc_slot();
        if (dslot == 0) return 0;
    }

    const bool is_bcn = !render_target && (fmt == TextureFormat::DXT1 || fmt == TextureFormat::DXT3 || fmt == TextureFormat::DXT5);
    const bool is_astc = !render_target && (fmt == TextureFormat::ASTC_4x4);
    DkImageFormat dk_fmt = DkImageFormat_RGBA8_Unorm;
    if (is_bcn) {
        if (fmt == TextureFormat::DXT1) dk_fmt = DkImageFormat_RGBA_BC1;
        else if (fmt == TextureFormat::DXT3) dk_fmt = DkImageFormat_RGBA_BC2;
        else dk_fmt = DkImageFormat_RGBA_BC3;
    } else if (is_astc) {
        dk_fmt = DkImageFormat_RGBA_ASTC_4x4;
    }
    dk::ImageLayout layout;
    uint32_t img_flags = (is_bcn || is_astc) ? 0u : static_cast<uint32_t>(DkImageFlags_Usage2DEngine);
    if (render_target) img_flags |= DkImageFlags_UsageRender | DkImageFlags_HwCompression;
    const bool force_one_gob = should_force_deko3d_one_gob_tile(height, is_bcn || is_astc, render_target);
    if (force_one_gob) img_flags |= DkImageFlags_CustomTileSize;
    const uint32_t max_mips = calc_mip_levels(width, height, render_target);
    const uint32_t mip_levels = is_bcn
        ? 1u
        : (is_astc ? std::clamp(req_mips ? req_mips : 1u, 1u, max_mips) : max_mips);
    dk::ImageLayoutMaker layout_maker{device_};
    layout_maker.setFlags(img_flags)
        .setFormat(dk_fmt)
        .setDimensions(width, height)
        .setMipLevels(mip_levels);
    if (force_one_gob) layout_maker.setTileSize(DkTileSize_OneGob);
    layout_maker.initialize(layout);

    const uint32_t align = std::max<uint32_t>(static_cast<uint32_t>(layout.getAlignment()), 256u);
    const uint32_t sz = static_cast<uint32_t>(layout.getSize());
    uint32_t off = tex_pool_.alloc(sz, align);
    if (off == UINT32_MAX) {
        reclaim_gpu_resources();
        off = tex_pool_.alloc(sz, align);
        if (off == UINT32_MAX) {
            free_desc_slots_.push_back(dslot);
            return 0;
        }
    }

    DkTex tex{};
    tex.alive = true;
    tex.image.initialize(layout, tex_memblock_, off);
    tex.color_off = off;
    tex.color_size = sz;
    tex.width = width;
    tex.height = height;
    tex.desc_slot = dslot;
    tex.mip_levels = mip_levels;
    tex.fmt = (is_bcn || is_astc) ? fmt : (opaque_alpha ? TextureFormat::RGBX8 : TextureFormat::RGBA8);
    tex.render_target = render_target;
    tex.opaque_alpha = opaque_alpha;

    if (render_target) {
        dk::ImageLayout dlayout;
        dk::ImageLayoutMaker{device_}
            .setFlags(DkImageFlags_UsageRender | DkImageFlags_HwCompression)
            .setFormat(DkImageFormat_Z24S8)
            .setDimensions(width, height)
            .initialize(dlayout);
        const uint32_t dalign = std::max<uint32_t>(static_cast<uint32_t>(dlayout.getAlignment()), 256u);
        const uint32_t dsz = static_cast<uint32_t>(dlayout.getSize());
        uint32_t doff = tex_pool_.alloc(dsz, dalign);
        if (doff == UINT32_MAX) {
            reclaim_gpu_resources();
            doff = tex_pool_.alloc(dsz, dalign);
        }
        if (doff != UINT32_MAX) {
            tex.depth_image.initialize(dlayout, tex_memblock_, doff);
            tex.depth_off = doff;
            tex.depth_size = dsz;
            tex.has_depth = true;
        }
        if (width >= width_ && height >= height_) {
            const uint32_t sw = std::max(1u, static_cast<uint32_t>((static_cast<uint64_t>(width) * 2u + 2u) / 3u));
            const uint32_t sh = std::max(1u, static_cast<uint32_t>((static_cast<uint64_t>(height) * 2u + 2u) / 3u));
            dk::ImageLayout slayout;
            dk::ImageLayoutMaker{device_}
                .setFlags(img_flags)
                .setFormat(dk_fmt)
                .setDimensions(sw, sh)
                .setMipLevels(1u)
                .initialize(slayout);
            const uint32_t salign = std::max<uint32_t>(static_cast<uint32_t>(slayout.getAlignment()), 256u);
            const uint32_t ssz = static_cast<uint32_t>(slayout.getSize());
            uint32_t soff = tex_pool_.alloc(ssz, salign);
            if (soff == UINT32_MAX) {
                reclaim_gpu_resources();
                soff = tex_pool_.alloc(ssz, salign);
            }
            if (soff != UINT32_MAX) {
                tex.scaled_image.initialize(slayout, tex_memblock_, soff);
                tex.scaled_color_off = soff;
                tex.scaled_color_size = ssz;
                tex.scaled_w = sw;
                tex.scaled_h = sh;
                tex.has_scaled = true;

                dk::ImageLayout sdlayout;
                dk::ImageLayoutMaker{device_}
                    .setFlags(DkImageFlags_UsageRender | DkImageFlags_HwCompression)
                    .setFormat(DkImageFormat_Z24S8)
                    .setDimensions(sw, sh)
                    .initialize(sdlayout);
                const uint32_t sdalign = std::max<uint32_t>(static_cast<uint32_t>(sdlayout.getAlignment()), 256u);
                const uint32_t sdsz = static_cast<uint32_t>(sdlayout.getSize());
                uint32_t sdoff = tex_pool_.alloc(sdsz, sdalign);
                if (sdoff == UINT32_MAX) {
                    reclaim_gpu_resources();
                    sdoff = tex_pool_.alloc(sdsz, sdalign);
                }
                if (sdoff != UINT32_MAX) {
                    tex.scaled_depth_image.initialize(sdlayout, tex_memblock_, sdoff);
                    tex.scaled_depth_off = sdoff;
                    tex.scaled_depth_size = sdsz;
                    tex.has_scaled_depth = true;
                }
            }
        }
        auto clear_rt_pair = [&](dk::CmdBuf& cmd, const dk::Image& cimg, const dk::Image* dimg, uint32_t w, uint32_t h) {
            dk::ImageView cv{cimg};
            if (dimg) {
                dk::ImageView dv{*dimg};
                cmd.bindRenderTargets(&cv, &dv);
            } else {
                cmd.bindRenderTargets(&cv, nullptr);
            }
            cmd.setViewports(0, {DkViewport{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f}});
            cmd.setScissors(0, {DkScissor{0, 0, w, h}});
            cmd.clearColor(0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, opaque_alpha ? 1.0f : 0.0f);
            if (dimg) cmd.clearDepthStencil(true, 1.0f, 0xffu, 0u);
        };
        if (in_frame_) {
            auto& cb = cur_cmdbuf();
            cb.tiledCacheOp(DkTiledCacheOp_Flush);
            clear_rt_pair(cb, tex.image, tex.has_depth ? &tex.depth_image : nullptr, width, height);
            if (tex.has_scaled) {
                clear_rt_pair(cb, tex.scaled_image, tex.has_scaled_depth ? &tex.scaled_depth_image : nullptr, tex.scaled_w, tex.scaled_h);
            }
            cb.tiledCacheOp(DkTiledCacheOp_Flush);
            cb.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
            rt_dirty_ = true;
        } else {
            wait_all_idle();
            upload_cmdbuf_.clear();
            clear_rt_pair(upload_cmdbuf_, tex.image, tex.has_depth ? &tex.depth_image : nullptr, width, height);
            if (tex.has_scaled) {
                clear_rt_pair(upload_cmdbuf_, tex.scaled_image, tex.has_scaled_depth ? &tex.scaled_depth_image : nullptr, tex.scaled_w, tex.scaled_h);
            }
            upload_cmdbuf_.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
            queue_.submitCommands(upload_cmdbuf_.finishList());
            queue_.waitIdle();
            reset_cmdbuf_if_overflowed(-1);
            images_dirty_ = true;
        }
    }

    auto* img_descs = reinterpret_cast<dk::ImageDescriptor*>(desc_memblock_.getCpuAddr());
    dk::ImageView desc_view{active_color_image(tex)};
    if (opaque_alpha) {
        desc_view.setSwizzle(DkImageSwizzle_Red, DkImageSwizzle_Green, DkImageSwizzle_Blue, DkImageSwizzle_One);
    }
    img_descs[tex.desc_slot].initialize(desc_view);
    descriptors_dirty_ = true;

    const uint32_t h = alloc_tex_handle();
    textures_[h] = tex;
    return h;
}

void Deko3dBackend::update_texture(TextureHandle h, const void* data, size_t size) {
    if (h == 0 || h >= textures_.size() || !textures_[h].alive || textures_[h].is_depth_only || !data) return;
    ++stat_tex_up_;
    DkTex& t = textures_[h];
    if (t.opaque_alpha) {
        t.all_pixels_opaque = true;
    } else if (!t.render_target) {
        const auto* px = static_cast<const uint8_t*>(data);
        if (t.fmt == TextureFormat::DXT1) {
            const size_t nblocks = std::min(size / 8u, static_cast<size_t>((t.width + 3u) / 4u) * ((t.height + 3u) / 4u));
            bool all_op = (nblocks > 0u);
            for (size_t i = 0; i < nblocks; ++i) {
                const uint8_t* b = px + i * 8u;
                const uint16_t c0 = static_cast<uint16_t>(b[0] | (b[1] << 8));
                const uint16_t c1 = static_cast<uint16_t>(b[2] | (b[3] << 8));
                if (c0 <= c1) {
                    uint32_t cbits = 0;
                    std::memcpy(&cbits, b + 4u, 4u);
                    if ((cbits & (cbits >> 1) & 0x55555555u) != 0u) {
                        all_op = false;
                        break;
                    }
                }
            }
            t.all_pixels_opaque = all_op;
        } else if (t.fmt == TextureFormat::DXT3) {
            const size_t nblocks = std::min(size / 16u, static_cast<size_t>((t.width + 3u) / 4u) * ((t.height + 3u) / 4u));
            bool all_op = (nblocks > 0u);
            for (size_t i = 0; i < nblocks; ++i) {
                uint64_t a = 0;
                std::memcpy(&a, px + i * 16u, 8u);
                if (a != UINT64_MAX) { all_op = false; break; }
            }
            t.all_pixels_opaque = all_op;
        } else if (t.fmt == TextureFormat::DXT5) {
            const size_t nblocks = std::min(size / 16u, static_cast<size_t>((t.width + 3u) / 4u) * ((t.height + 3u) / 4u));
            bool all_op = (nblocks > 0u);
            for (size_t i = 0; i < nblocks; ++i) {
                const uint8_t* b = px + i * 16u;
                const uint8_t a0 = b[0], a1 = b[1];
                if (a0 == 255u && a1 == 255u) {
                    uint64_t abits = 0;
                    for (int k = 0; k < 6; ++k) abits |= static_cast<uint64_t>(b[2 + k]) << (k * 8);
                    for (int p = 0; p < 16; ++p) {
                        if (((abits >> (p * 3)) & 7u) == 6u) { all_op = false; break; }
                    }
                    if (!all_op) break;
                } else if (a0 == 255u && a1 < 255u) {
                    uint64_t abits = 0;
                    for (int k = 0; k < 6; ++k) abits |= static_cast<uint64_t>(b[2 + k]) << (k * 8);
                    if (abits != 0ull) { all_op = false; break; }
                } else {
                    all_op = false;
                    break;
                }
            }
            t.all_pixels_opaque = all_op;
        } else {
            const size_t nbytes = std::min(size, static_cast<size_t>(t.width) * t.height * 4u);
            bool all_255 = (nbytes >= 4u);
            for (size_t i = 3u; i < nbytes; i += 4u) {
                if (px[i] != 255u) {
                    all_255 = false;
                    break;
                }
            }
            t.all_pixels_opaque = all_255;
        }
    }
    upload_texture_to_image(t, data, size);
}

void Deko3dBackend::update_texture_mips(TextureHandle h, const void* data, size_t size,
                                        uint32_t mip_levels, bool all_pixels_opaque) {
    if (h == 0 || h >= textures_.size() || !textures_[h].alive || textures_[h].is_depth_only || !data) return;
    DkTex& t = textures_[h];
    if (t.fmt != TextureFormat::ASTC_4x4) {
        update_texture(h, data, size);
        return;
    }
    ++stat_tex_up_;
    t.all_pixels_opaque = all_pixels_opaque || t.opaque_alpha;
    upload_astc_mips_to_image(t, data, size, mip_levels);
}

bool Deko3dBackend::read_texture(TextureHandle h, uint8_t* rgba_out, size_t size) {
    if (!initialized_ || h == 0 || h >= textures_.size() || !textures_[h].alive || textures_[h].is_depth_only || !rgba_out) return false;
    ++stat_read_tex_;
    const DkTex& t = textures_[h];
    const size_t bytes = static_cast<size_t>(t.width) * t.height * 4u;
    if (bytes == 0 || bytes > size || bytes > kStagingPoolSize) return false;
    if (in_frame_) {
        flush_cmdbuf_mid_frame();
    } else {
        wait_all_idle();
    }
    upload_cmdbuf_.clear();
    if (use_scaled_rt_ && t.has_scaled) {
        const DkImageRect src_rect{0, 0, 0, t.scaled_w, t.scaled_h, 1};
        const DkImageRect dst_rect{0, 0, 0, t.width, t.height, 1};
        upload_cmdbuf_.blitImage(dk::ImageView{t.scaled_image}, src_rect, dk::ImageView{t.image}, dst_rect, DkBlitFlag_FilterLinear);
        upload_cmdbuf_.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    }
    dk::ImageView view{t.image};
    const DkCopyBuf dst{staging_memblocks_[0].getGpuAddr(), 0, 0};
    const DkImageRect rect{0, 0, 0, t.width, t.height, 1};
    upload_cmdbuf_.copyImageToBuffer(view, rect, dst);
    upload_cmdbuf_.barrier(DkBarrier_Full, DkInvalidateFlags_L2Cache);
    queue_.submitCommands(upload_cmdbuf_.finishList());
    queue_.waitIdle();
    reset_cmdbuf_if_overflowed(-1);
    std::memcpy(rgba_out, staging_memblocks_[0].getCpuAddr(), bytes);
    return true;
}

void Deko3dBackend::destroy_texture(TextureHandle h) {
    if (h == 0 || h >= textures_.size() || !textures_[h].alive) return;
    if (active_rt_ == h) { active_rt_ = 0; rt_dirty_ = true; }
    if (active_ds_ == h) { active_ds_ = 0; rt_dirty_ = true; }
    for (auto& bt : bound_tex_) {
        if (bt == h) bt = 0;
    }
    const DkTex& t = textures_[h];
    RetiredResource r{};
    r.is_tex = true;
    r.off0 = t.color_off;
    r.sz0 = t.color_size;
    r.off1 = t.depth_off;
    r.sz1 = t.depth_size;
    r.desc_slot = t.desc_slot;
    retire_or_free(r);
    if (t.scaled_color_size > 0 || t.scaled_depth_size > 0) {
        RetiredResource rs{};
        rs.is_tex = true;
        rs.off0 = t.scaled_color_off;
        rs.sz0 = t.scaled_color_size;
        rs.off1 = t.scaled_depth_off;
        rs.sz1 = t.scaled_depth_size;
        rs.desc_slot = 0;
        retire_or_free(rs);
    }
    textures_[h].alive = false;
    free_tex_handles_.push_back(h);
}

void Deko3dBackend::set_render_target(TextureHandle color, TextureHandle depth) {
    if (active_rt_ == color && active_ds_ == depth) {
        if (has_custom_vp_) {
            has_custom_vp_ = false;
            if (initialized_ && in_frame_ && !rt_dirty_) {
                apply_active_viewport_scissor();
            }
        }
        return;
    }
    active_rt_ = color;
    active_ds_ = depth;
    has_custom_vp_ = false;
    rt_dirty_ = true;
}

ShaderHandle Deko3dBackend::load_shader_pair(uint32_t vs_id, uint32_t ps_id) {
    if (vs_id == 0 && ps_id == 0) return 1u;
    auto is_loaded = [&](uint32_t sid) -> bool {
        if (sid < 100u) return false;
        const uint32_t idx = sid - 100u;
        return idx < loaded_shaders_.size() && shader_loaded_[idx];
    };
    const uint32_t ok_vs = is_loaded(vs_id) ? vs_id : 0u;
    const uint32_t ok_ps = is_loaded(ps_id) ? ps_id : 0u;
    if (ok_vs == 0u && ok_ps == 0u) return 1u;
    return (ok_vs << 16) | ok_ps;
}

bool Deko3dBackend::compute_draw_v2_alpha_one(BufferHandle vb, uint32_t stride, BufferHandle ib, uint32_t index_count,
                                              uint32_t start_index, int32_t base_vertex, VertexLayout layout, bool index_32bit) {
    if (vb == 0 || vb >= buffers_.size() || !buffers_[vb].alive) return false;
    DkBuf& vbuf = buffers_[vb];
    if (layout == VertexLayout::UiSimple || layout == VertexLayout::Quad4Uv) {
        if (vbuf.v2_alpha_scanned && vbuf.v2_alpha_stride == stride) return vbuf.all_v2_alpha_one;
        return false;
    }
    if (layout != VertexLayout::Mesh7Vec4 || stride < 48u || vbuf.dynamic) return false;

    if (!vbuf.v2_alpha_scanned || vbuf.v2_alpha_stride != stride) {
        const uint8_t* bytes = !vbuf.shadow.empty()
            ? vbuf.shadow.data()
            : (vbuf.active_in_ring
                   ? (static_cast<const uint8_t*>(dynamic_ring_memblocks_[vbuf.active_ring_slot].getCpuAddr()) + vbuf.active_offset)
                   : (static_cast<const uint8_t*>(data_memblock_.getCpuAddr()) + vbuf.offset));
        const size_t vcnt = vbuf.size / stride;
        bool all_one = (vcnt > 0u);
        vbuf.v2_alpha_flags.resize(vcnt);
        for (size_t vi = 0; vi < vcnt; ++vi) {
            float a = 0.0f;
            std::memcpy(&a, bytes + vi * stride + 44u, 4u);
            const uint8_t ok = (a >= 0.996f) ? 1u : 0u;
            vbuf.v2_alpha_flags[vi] = ok;
            if (!ok) all_one = false;
        }
        if (all_one) {
            vbuf.v2_alpha_flags.clear();
            vbuf.v2_alpha_flags.shrink_to_fit();
        }
        vbuf.all_v2_alpha_one = all_one;
        vbuf.v2_alpha_stride = stride;
        vbuf.v2_alpha_scanned = true;
    }

    if (vbuf.all_v2_alpha_one) return true;
    if (vbuf.v2_alpha_flags.empty() || ib == 0 || ib >= buffers_.size() || !buffers_[ib].alive) return false;
    const DkBuf& ibuf = buffers_[ib];
    if (ibuf.dynamic || index_count == 0u) return false;

    const DrawV2AlphaKey key{
        vb, ib, vbuf.content_gen, ibuf.content_gen,
        start_index, index_count, base_vertex,
        (stride << 1) | (index_32bit ? 1u : 0u),
    };
    if (auto it = draw_v2_alpha_cache_.find(key); it != draw_v2_alpha_cache_.end()) {
        return it->second;
    }

    const uint8_t* ib_bytes = !ibuf.shadow.empty()
        ? ibuf.shadow.data()
        : (ibuf.active_in_ring
               ? (static_cast<const uint8_t*>(dynamic_ring_memblocks_[ibuf.active_ring_slot].getCpuAddr()) + ibuf.active_offset)
               : (static_cast<const uint8_t*>(data_memblock_.getCpuAddr()) + ibuf.offset));
    const size_t elem_sz = index_32bit ? 4u : 2u;
    const size_t need_bytes = (static_cast<size_t>(start_index) + index_count) * elem_sz;
    bool range_one = (need_bytes <= ibuf.size);
    const size_t vcnt = vbuf.v2_alpha_flags.size();
    const uint8_t* flags = vbuf.v2_alpha_flags.data();
    if (range_one) {
        if (index_32bit) {
            const auto* idx32 = reinterpret_cast<const uint32_t*>(ib_bytes) + start_index;
            for (uint32_t i = 0; i < index_count; ++i) {
                const int64_t vi = static_cast<int64_t>(idx32[i]) + static_cast<int64_t>(base_vertex);
                if (vi < 0 || static_cast<size_t>(vi) >= vcnt || flags[vi] == 0u) {
                    range_one = false;
                    break;
                }
            }
        } else {
            const auto* idx16 = reinterpret_cast<const uint16_t*>(ib_bytes) + start_index;
            for (uint32_t i = 0; i < index_count; ++i) {
                const int64_t vi = static_cast<int64_t>(idx16[i]) + static_cast<int64_t>(base_vertex);
                if (vi < 0 || static_cast<size_t>(vi) >= vcnt || flags[vi] == 0u) {
                    range_one = false;
                    break;
                }
            }
        }
    }

    if (draw_v2_alpha_cache_.size() >= 16384u) {
        draw_v2_alpha_cache_.clear();
    }
    draw_v2_alpha_cache_.emplace(key, range_one);
    return range_one;
}

Deko3dDrawAlphaState Deko3dBackend::build_draw_alpha_state(bool v2_alpha_one) const {
    auto tex_opaque = [&](uint32_t th) -> bool {
        return (th == 0) ||
               (th < textures_.size() && textures_[th].alive &&
                (textures_[th].opaque_alpha || textures_[th].all_pixels_opaque));
    };
    Deko3dDrawAlphaState st{};
    st.vs_id = active_shader_pair_ >> 16;
    st.ps_id = active_shader_pair_ & 0xffffu;
    st.afunc = static_cast<int>(ps_consts_[19u * 4u + 0u] + 0.5f);
    st.aref = ps_consts_[19u * 4u + 1u];
    st.s0_aop = static_cast<int>(ps_consts_[17u * 4u + 1u] + 0.5f);
    st.s0_apk = static_cast<int>(ps_consts_[17u * 4u + 3u] + 0.5f);
    st.s1_cop = static_cast<int>(ps_consts_[19u * 4u + 2u] + 0.5f);
    st.s1_aop = static_cast<int>(ps_consts_[18u * 4u + 3u] + 0.5f);
    st.depth_write = current_depth_.write_enabled;
    st.blend_enabled = current_blend_.enabled;
    st.blend_src = current_blend_.src_factor;
    st.blend_dst = current_blend_.dst_factor;
    st.blend_op = current_blend_.op;
    st.tex0_opaque = tex_opaque(bound_tex_[0]);
    st.tex1_opaque = tex_opaque(bound_tex_[1]);
    st.tex2_opaque = tex_opaque(bound_tex_[2]);
    st.tex3_opaque = tex_opaque(bound_tex_[3]);
    st.v2_alpha_one = v2_alpha_one;
    st.vs_consts = vs_consts_.data();
    return st;
}

bool Deko3dBackend::is_opaque_draw(bool v2_alpha_one) const {
    return classify_deko3d_opaque_draw(build_draw_alpha_state(v2_alpha_one));
}

bool Deko3dBackend::can_disable_opaque_blend(bool v2_alpha_one) const {
    return classify_deko3d_disable_opaque_blend(build_draw_alpha_state(v2_alpha_one));
}

void Deko3dBackend::bind_shaders(ShaderHandle pair) {
    active_shader_pair_ = pair ? pair : 1u;
    sync_bound_shaders();
}

void Deko3dBackend::sync_bound_shaders(bool v2_alpha_one) {
    if (!initialized_ || !in_frame_ || !default_shaders_loaded_) return;
    const bool alpha_test_on = !is_opaque_draw(v2_alpha_one);
    const int s0_cop = static_cast<int>(ps_consts_[17u * 4u + 0u] + 0.5f);
    const int s0_aop = static_cast<int>(ps_consts_[17u * 4u + 1u] + 0.5f);
    const int s0_cpk = static_cast<int>(ps_consts_[17u * 4u + 2u] + 0.5f);
    const int s0_apk = static_cast<int>(ps_consts_[17u * 4u + 3u] + 0.5f);
    const int s1_cop = static_cast<int>(ps_consts_[19u * 4u + 2u] + 0.5f);
    const int flags = static_cast<int>(ps_consts_[19u * 4u + 3u] + 0.5f) & 3;
    const int afunc = static_cast<int>(ps_consts_[19u * 4u + 0u] + 0.5f);
    const bool std_mod = (s0_cop == 4 && is_std_mod_pair(s0_cpk) && s0_aop == 4 && is_std_mod_pair(s0_apk) && s1_cop <= 1);

    // Encode specialized FF fragment shader variant in low 4 bits of key.
    uint32_t variant = alpha_test_on ? 1u : 0u;
    if (std_mod) {
        if (!alpha_test_on) {
            if (flags == 0) variant = 2u;      // fast_opaque
            else if (flags == 1) variant = 3u; // fast_fog_opaque
            else if (flags == 2) variant = 4u; // fast_spec_opaque
            else if (flags == 3) variant = 5u; // fast_specfog_opaque
        } else if (afunc == 5) {
            variant = 6u;                      // fast_cutout
        }
    }
    const uint32_t key = (active_shader_pair_ << 4) | variant;
    if (cmd_shader_key_ == key) return;
    cmd_shader_key_ = key;

    if (active_shader_pair_ == 1u) {
        const dk::Shader* fs = &default_fs_;
        if (!alpha_test_on) {
            if (std_mod && default_ui_fast_opaque_loaded_) fs = &default_ui_fast_opaque_fs_;
            else if (default_ui_opaque_loaded_) fs = &default_ui_opaque_fs_;
        } else if (variant == 6u && default_ui_fast_cutout_loaded_) {
            fs = &default_ui_fast_cutout_fs_;
        }
        cur_cmdbuf().bindShaders(DkStageFlag_GraphicsMask, {&default_vs_, fs});
        return;
    }
    const uint32_t vs_id = active_shader_pair_ >> 16;
    const uint32_t ps_id = active_shader_pair_ & 0xffffu;
    const dk::Shader* vs = &default_vs_;
    const dk::Shader* fs = (!alpha_test_on && default_ui_opaque_loaded_) ? &default_ui_opaque_fs_ : &default_fs_;
    if (vs_id >= 100u && (vs_id - 100u) < loaded_shaders_.size() && shader_loaded_[vs_id - 100u]) {
        vs = &loaded_shaders_[vs_id - 100u];
        if (ps_id >= 100u && (ps_id - 100u) < loaded_shaders_.size() && shader_loaded_[ps_id - 100u]) {
            const uint32_t pidx = ps_id - 100u;
            fs = (!alpha_test_on && shader_opaque_loaded_[pidx]) ? &loaded_shaders_opaque_[pidx] : &loaded_shaders_[pidx];
        } else if (variant == 2u && mesh_ff_fast_opaque_loaded_) {
            fs = &mesh_ff_fast_opaque_fs_;
        } else if (variant == 3u && mesh_ff_fast_fog_opaque_loaded_) {
            fs = &mesh_ff_fast_fog_opaque_fs_;
        } else if (variant == 4u && mesh_ff_fast_spec_opaque_loaded_) {
            fs = &mesh_ff_fast_spec_opaque_fs_;
        } else if (variant == 5u && mesh_ff_fast_specfog_opaque_loaded_) {
            fs = &mesh_ff_fast_specfog_opaque_fs_;
        } else if (variant == 6u && mesh_ff_fast_cutout_loaded_) {
            fs = &mesh_ff_fast_cutout_fs_;
        } else if (!alpha_test_on && mesh_ff_opaque_loaded_) {
            fs = &mesh_ff_opaque_fs_;
        } else if (mesh_ff_loaded_) {
            fs = &mesh_ff_fs_;
        }
    } else if (ps_id >= 100u && quad_4uv_loaded_ && (ps_id - 100u) < loaded_shaders_.size() && shader_loaded_[ps_id - 100u]) {
        vs = &quad_4uv_vs_;
        const uint32_t pidx = ps_id - 100u;
        fs = (!alpha_test_on && shader_opaque_loaded_[pidx]) ? &loaded_shaders_opaque_[pidx] : &loaded_shaders_[pidx];
    }
    cur_cmdbuf().bindShaders(DkStageFlag_GraphicsMask, {vs, fs});
}

void Deko3dBackend::set_vs_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) {
    if (!vec4_data || vec4_count == 0 || start_reg + vec4_count > 97u) return;
    float* dst = vs_consts_.data() + start_reg * 4u;
    const size_t bytes = static_cast<size_t>(vec4_count) * 16u;
    if (std::memcmp(dst, vec4_data, bytes) != 0) {
        std::memcpy(dst, vec4_data, bytes);
        vs_ubo_dirty_ = true;
    }
}

void Deko3dBackend::set_ps_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) {
    if (!vec4_data || vec4_count == 0 || start_reg + vec4_count > 20u) return;
    float* dst = ps_consts_.data() + start_reg * 4u;
    const size_t bytes = static_cast<size_t>(vec4_count) * 16u;
    if (std::memcmp(dst, vec4_data, bytes) != 0) {
        std::memcpy(dst, vec4_data, bytes);
        ps_ubo_dirty_ = true;
    }
}

void Deko3dBackend::set_blend_state(const BlendState& state) {
    current_blend_ = state;
    if (!initialized_ || !in_frame_) return;
    if (cmd_blend_valid_ && cmd_blend_.enabled == state.enabled &&
        cmd_blend_.src_factor == state.src_factor && cmd_blend_.dst_factor == state.dst_factor &&
        cmd_blend_.op == state.op) {
        return;
    }
    cmd_blend_ = state;
    cmd_blend_valid_ = true;
    const bool eff_blend = state.enabled &&
        !(state.src_factor == 2u && state.dst_factor == 1u && state.op <= 1u);
    if (cmd_blend_enabled_ != eff_blend) {
        dk::ColorState cs;
        cs.setBlendEnable(0, eff_blend);
        cur_cmdbuf().bindColorState(cs);
        cmd_blend_enabled_ = eff_blend;
    }
    dk::BlendState bs;
    bs.srcColorBlendFactor = map_d3d_blend(state.src_factor);
    bs.dstColorBlendFactor = map_d3d_blend(state.dst_factor);
    bs.srcAlphaBlendFactor = map_d3d_blend(state.src_factor);
    bs.dstAlphaBlendFactor = map_d3d_blend(state.dst_factor);
    bs.colorBlendOp = map_d3d_blend_op(state.op);
    bs.alphaBlendOp = map_d3d_blend_op(state.op);
    cur_cmdbuf().bindBlendStates(0, {bs});
}

void Deko3dBackend::set_depth_state(const DepthState& state) {
    current_depth_ = state;
    if (!initialized_ || !in_frame_) return;
    if (cmd_depth_valid_ && cmd_depth_.test_enabled == state.test_enabled &&
        cmd_depth_.write_enabled == state.write_enabled &&
        cmd_depth_.compare_func == state.compare_func) {
        return;
    }
    cmd_depth_ = state;
    cmd_depth_valid_ = true;
    dk::DepthStencilState ds;
    ds.setDepthTestEnable(state.test_enabled);
    ds.setDepthWriteEnable(state.write_enabled);
    ds.setDepthCompareOp(map_d3d_cmp(state.compare_func));
    cur_cmdbuf().bindDepthStencilState(ds);
}

void Deko3dBackend::set_cull_mode(uint8_t d3d_cull_mode, bool /*flip_winding*/) {
    current_cull_mode_ = d3d_cull_mode;
    if (!initialized_ || !in_frame_) return;
    if (cmd_cull_mode_ == d3d_cull_mode) return;
    cmd_cull_mode_ = d3d_cull_mode;
    dk::RasterizerState rs;
    rs.setFrontFace(DkFrontFace_CW);
    rs.setCullMode(d3d_cull_mode == 1u ? DkFace_None
                                       : (d3d_cull_mode == 2u ? DkFace_Front : DkFace_Back));
    cur_cmdbuf().bindRasterizerState(rs);
}

void Deko3dBackend::bind_texture(uint32_t stage, TextureHandle tex) {
    if (stage < bound_tex_.size()) bound_tex_[stage] = tex;
}

void Deko3dBackend::set_sampler_wrap(uint32_t stage, uint8_t addr_u, uint8_t addr_v) {
    if (stage >= bound_samp_.size()) return;
    auto to_bits = [](uint8_t d3d_addr) -> uint8_t {
        switch (d3d_addr) {
            case 2u: return 1u; // D3DTADDRESS_MIRROR
            case 3u: return 2u; // D3DTADDRESS_CLAMP
            case 4u: return 3u; // D3DTADDRESS_BORDER
            case 5u: return 2u; // D3DTADDRESS_MIRRORONCE
            default: return 0u; // D3DTADDRESS_WRAP
        }
    };
    bound_samp_[stage] = static_cast<uint8_t>((bound_samp_[stage] & ~0x0fu) |
                                              to_bits(addr_u) | (to_bits(addr_v) << 2));
}

void Deko3dBackend::set_sampler_filter(uint32_t stage, bool point_filter, bool no_mip) {
    if (stage >= bound_samp_.size()) return;
    bound_samp_[stage] = static_cast<uint8_t>((bound_samp_[stage] & ~0x30u) |
                                              (point_filter ? 0x10u : 0u) | (no_mip ? 0x20u : 0u));
}

void Deko3dBackend::draw_indexed(PrimitiveTopology topo, BufferHandle vb, uint32_t stride, BufferHandle ib, uint32_t index_count,
                                 uint32_t start_index, int32_t base_vertex, VertexLayout layout, bool index_32bit) {
    if (!initialized_ || !default_shaders_loaded_ || index_count == 0) return;
    if (vb == 0 || vb >= buffers_.size() || !buffers_[vb].alive ||
        ib == 0 || ib >= buffers_.size() || !buffers_[ib].alive) return;
    ensure_in_frame();
    flush_render_target();
    const bool draw_v2_alpha_one = compute_draw_v2_alpha_one(vb, stride, ib, index_count, start_index, base_vertex, layout, index_32bit);
    sync_bound_shaders(draw_v2_alpha_one);
    ++stat_draws_;
    const uint32_t draw_tris = (topo == PrimitiveTopology::TriangleList)
                                   ? (index_count / 3u)
                                   : ((topo == PrimitiveTopology::TriangleStrip || topo == PrimitiveTopology::TriangleFan)
                                          ? (index_count >= 2u ? index_count - 2u : 0u)
                                          : 0u);
    stat_tris_ += draw_tris;
    {
        const bool skip_blend = can_disable_opaque_blend(draw_v2_alpha_one);
        const bool eff_blend = current_blend_.enabled && !skip_blend;
        if (cmd_blend_enabled_ != eff_blend) {
            dk::ColorState cs;
            cs.setBlendEnable(0, eff_blend);
            cur_cmdbuf().bindColorState(cs);
            cmd_blend_enabled_ = eff_blend;
        }
#ifdef ZWEINX_PROFILE_RECOMP
        const int af = static_cast<int>(ps_consts_[19u * 4u + 0u] + 0.5f);
        if (af >= 0 && af <= 8) ++stat_afunc_hist_[af];
        if (af == 5) {
            if (current_blend_.enabled) ++stat_af5_blend_;
            if (ps_consts_[19u * 4u + 1u] > 0.51f) ++stat_af5_arefhi_;
            const uint32_t th0 = bound_tex_[0];
            if (th0 != 0 && th0 < textures_.size() && textures_[th0].alive &&
                !textures_[th0].opaque_alpha && !textures_[th0].all_pixels_opaque) {
                ++stat_af5_textrans_;
            }
        }
        if (!current_depth_.write_enabled) ++stat_zw0_;
        if (skip_blend) ++stat_bl_noop_;
        if ((cmd_shader_key_ & 0xfu) >= 2u) ++stat_fast_sh_;
        if (current_cull_mode_ < 4u) ++stat_cull_hist_[current_cull_mode_];
        const uint32_t pcnt = slot_pass_count_[frame_slot_];
        if (pcnt > 0u && pcnt <= kMaxGpuPasses) {
            auto& pm = slot_passes_[frame_slot_][pcnt - 1u];
            pm.draws += 1u;
            pm.tris += draw_tris;
            if ((cmd_shader_key_ & 0xfu) < 2u) pm.non_fast += 1u;
            if (!is_opaque_draw(draw_v2_alpha_one)) pm.cutout += 1u;
            if (!current_depth_.write_enabled) pm.zw0 += 1u;
            if ((active_shader_pair_ & 0xffffu) >= 100u) pm.custom_ps += 1u;
            if (ps_consts_[19u * 4u + 2u] > 1.5f) pm.multi_tex += 1u;
            if (has_custom_vp_) {
                pm.vpw = static_cast<uint32_t>(std::max(0.0f, current_vp_.width));
                pm.vph = static_cast<uint32_t>(std::max(0.0f, current_vp_.height));
            } else {
                pm.vpw = pm.rw;
                pm.vph = pm.rh;
            }
        }
        if (is_opaque_draw(draw_v2_alpha_one) && ((active_shader_pair_ & 0xffffu) < 100u)) {
            ++stat_opaque_draws_;
        }
#endif
    }

    auto resolve_buf = [&](DkBuf& b, BufferHandle bh) -> std::pair<DkGpuAddr, uint32_t> {
        if (b.dynamic) {
            return {dynamic_ring_memblocks_[b.active_ring_slot].getGpuAddr() + b.active_offset,
                    static_cast<uint32_t>(b.active_size)};
        }
        if (b.active_in_ring && b.active_ring_slot != frame_slot_) {
            const uint8_t* src_cpu = !b.shadow.empty()
                ? b.shadow.data()
                : (static_cast<const uint8_t*>(dynamic_ring_memblocks_[b.active_ring_slot].getCpuAddr()) + b.active_offset);
            if (b.data_used_epoch <= completed_epoch_) {
                std::memcpy(static_cast<uint8_t*>(data_memblock_.getCpuAddr()) + b.offset, src_cpu, b.size);
                b.shadow.clear();
                b.shadow.shrink_to_fit();
                b.active_in_ring = false;
                buf_cache_dirty_ = true;
            } else {
                const uint32_t off = ring_alloc(b.size);
                if (off != UINT32_MAX) {
                    std::memcpy(static_cast<uint8_t*>(dynamic_ring_memblocks_[frame_slot_].getCpuAddr()) + off,
                                src_cpu, b.size);
                    b.active_ring_slot = frame_slot_;
                    b.active_offset = off;
                    slot_renamed_[frame_slot_].push_back(bh);
                }
            }
        }
        b.used_epoch = epoch_;
        if (b.active_in_ring) {
            return {dynamic_ring_memblocks_[b.active_ring_slot].getGpuAddr() + b.active_offset,
                    static_cast<uint32_t>(b.size)};
        }
        b.data_used_epoch = epoch_;
        return {data_memblock_.getGpuAddr() + b.offset, static_cast<uint32_t>(b.size)};
    };

    if ((vs_ubo_dirty_ || ps_ubo_dirty_) &&
        align_up(ubo_ring_cursors_[frame_slot_], DK_UNIFORM_BUF_ALIGNMENT) + kVsUboSize + kPsUboSize > kUboRingSize) {
        flush_cmdbuf_mid_frame();
    }

    const auto [vb_addr, vb_sz] = resolve_buf(buffers_[vb], vb);
    const auto [ib_addr, ib_sz] = resolve_buf(buffers_[ib], ib);
    (void)ib_sz;
    if (vb_sz == 0) return;

    auto& cb = cur_cmdbuf();

    if (descriptors_dirty_ || images_dirty_ || buf_cache_dirty_) {
        uint32_t inv = 0;
        if (descriptors_dirty_) inv |= DkInvalidateFlags_Descriptors;
        if (images_dirty_) inv |= DkInvalidateFlags_Image;
        if (buf_cache_dirty_) inv |= DkInvalidateFlags_L2Cache;
        cb.barrier(DkBarrier_None, inv);
        descriptors_dirty_ = false;
        images_dirty_ = false;
        buf_cache_dirty_ = false;
    }

    // Ring-buffered UBO slices let Maxwell overlap draw calls without per-draw pushConstants WFI stalls.
    if (vs_ubo_dirty_ || ps_ubo_dirty_) {
        auto* ubo_cpu = static_cast<uint8_t*>(ubo_ring_memblocks_[frame_slot_].getCpuAddr());
        const DkGpuAddr ubo_gpu = ubo_ring_memblocks_[frame_slot_].getGpuAddr();
        if (vs_ubo_dirty_) {
            const uint32_t off = align_up(ubo_ring_cursors_[frame_slot_], DK_UNIFORM_BUF_ALIGNMENT);
            ubo_ring_cursors_[frame_slot_] = off + kVsUboSize;
            std::memcpy(ubo_cpu + off, vs_consts_.data(), kVsUboCopySize);
            cur_cmdbuf().bindUniformBuffer(DkStage_Vertex, 0, ubo_gpu + off, kVsUboSize);
            vs_ubo_dirty_ = false;
        }
        if (ps_ubo_dirty_) {
            const uint32_t off = align_up(ubo_ring_cursors_[frame_slot_], DK_UNIFORM_BUF_ALIGNMENT);
            ubo_ring_cursors_[frame_slot_] = off + kPsUboSize;
            std::memcpy(ubo_cpu + off, ps_consts_.data(), kPsUboCopySize);
            cur_cmdbuf().bindUniformBuffer(DkStage_Fragment, 1, ubo_gpu + off, kPsUboSize);
            ps_ubo_dirty_ = false;
        }
    }

    uint32_t used_stages = 0x1u;
    if (active_shader_pair_ != 1u) {
        const uint32_t vs_id = active_shader_pair_ >> 16;
        const uint32_t ps_id = active_shader_pair_ & 0xffffu;
        if (ps_id >= 100u) {
            if (ps_id == 100u) used_stages = 0xfu;
            else if (ps_id == 102u || ps_id == 103u) used_stages = 0x1u;
            else used_stages = 0x7u;
        } else if (vs_id >= 100u) {
            used_stages = (ps_consts_[19u * 4u + 2u] > 1.5f) ? 0x3u : 0x1u;
        }
    }

    uint32_t self_copy_slot = 0;
    if (active_rt_ != 0 && active_rt_ < textures_.size() && textures_[active_rt_].alive && !textures_[active_rt_].is_depth_only) {
        bool self_sampled = false;
        for (uint32_t s = 0; s < 4u; ++s) {
            if (((used_stages >> s) & 1u) != 0u && bound_tex_[s] == active_rt_) {
                self_sampled = true;
                break;
            }
        }
        if (self_sampled) {
            ++stat_self_copy_;
            const DkTex& rt = textures_[active_rt_];
            uint32_t rt_pw = 0, rt_ph = 0;
            active_tex_dims(rt, rt_pw, rt_ph);
            bool desc_updated = false;
            if (self_copy_desc_slot_ == 0) {
                if (!free_desc_slots_.empty()) {
                    self_copy_desc_slot_ = free_desc_slots_.back();
                    free_desc_slots_.pop_back();
                } else if (next_desc_slot_ < kMaxTextures) {
                    self_copy_desc_slot_ = next_desc_slot_++;
                }
            }
            if (self_copy_desc_slot_ != 0 && (self_copy_w_ != rt_pw || self_copy_h_ != rt_ph || self_copy_size_ == 0)) {
                if (self_copy_size_ != 0) {
                    RetiredResource rr{};
                    rr.is_tex = true;
                    rr.off0 = self_copy_off_;
                    rr.sz0 = self_copy_size_;
                    retire_queues_[frame_slot_].push_back(rr);
                }
                dk::ImageLayout sc_layout;
                dk::ImageLayoutMaker{device_}
                    .setFlags(DkImageFlags_Usage2DEngine)
                    .setFormat(DkImageFormat_RGBA8_Unorm)
                    .setDimensions(rt_pw, rt_ph)
                    .initialize(sc_layout);
                const uint32_t sc_align = std::max<uint32_t>(static_cast<uint32_t>(sc_layout.getAlignment()), 256u);
                const uint32_t sc_sz = static_cast<uint32_t>(sc_layout.getSize());
                uint32_t sc_off = tex_pool_.alloc(sc_sz, sc_align);
                if (sc_off == UINT32_MAX) {
                    flush_cmdbuf_mid_frame();
                    sc_off = tex_pool_.alloc(sc_sz, sc_align);
                }
                if (sc_off != UINT32_MAX) {
                    self_copy_img_.initialize(sc_layout, tex_memblock_, sc_off);
                    self_copy_off_ = sc_off;
                    self_copy_size_ = sc_sz;
                    self_copy_w_ = rt_pw;
                    self_copy_h_ = rt_ph;
                    desc_updated = true;
                } else {
                    self_copy_off_ = self_copy_size_ = self_copy_w_ = self_copy_h_ = 0;
                }
            }
            if (self_copy_desc_slot_ != 0 && self_copy_size_ != 0) {
                if (desc_updated || self_copy_opaque_ != rt.opaque_alpha) {
                    auto* img_descs = reinterpret_cast<dk::ImageDescriptor*>(desc_memblock_.getCpuAddr());
                    dk::ImageView sv{self_copy_img_};
                    if (rt.opaque_alpha) {
                        sv.setSwizzle(DkImageSwizzle_Red, DkImageSwizzle_Green, DkImageSwizzle_Blue, DkImageSwizzle_One);
                    }
                    img_descs[self_copy_desc_slot_].initialize(sv);
                    self_copy_opaque_ = rt.opaque_alpha;
                    desc_updated = true;
                }
                DkImageRect rect{0, 0, 0, rt_pw, rt_ph, 1};
                if (has_custom_vp_) {
                    const float sc_x = (rt.width > 0u) ? (static_cast<float>(rt_pw) / static_cast<float>(rt.width)) : 1.0f;
                    const float sc_y = (rt.height > 0u) ? (static_cast<float>(rt_ph) / static_cast<float>(rt.height)) : 1.0f;
                    const float vx = current_vp_.x * sc_x;
                    const float vy = current_vp_.y * sc_y;
                    const float vw = current_vp_.width * sc_x;
                    const float vh = current_vp_.height * sc_y;
                    const uint32_t sx = vx > 4.0f ? static_cast<uint32_t>(vx) - 4u : 0u;
                    const uint32_t sy = vy > 4.0f ? static_cast<uint32_t>(vy) - 4u : 0u;
                    const uint32_t ex = std::min(rt_pw, static_cast<uint32_t>(std::max(0.0f, vx + vw)) + 4u);
                    const uint32_t ey = std::min(rt_ph, static_cast<uint32_t>(std::max(0.0f, vy + vh)) + 4u);
                    if (ex > sx && ey > sy) {
                        rect = DkImageRect{sx, sy, 0, ex - sx, ey - sy, 1};
                    }
                }
                cb.tiledCacheOp(DkTiledCacheOp_Flush);
                cb.barrier(DkBarrier_Fragments, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
                cb.copyImage(dk::ImageView{active_color_image(rt)}, rect, dk::ImageView{self_copy_img_}, rect);
                cb.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache |
                                           (desc_updated ? DkInvalidateFlags_Descriptors : 0u));
                self_copy_slot = self_copy_desc_slot_;
            }
        }
    }

    const bool effect_no_aniso = !current_depth_.write_enabled && current_blend_.enabled;
    std::array<DkResHandle, 4> tex_handles{};
    for (uint32_t s = 0; s < 4u; ++s) {
        uint32_t slot = 0;
        const uint32_t th = bound_tex_[s];
        bool single_mip = (layout != VertexLayout::Mesh7Vec4);
        if (th == active_rt_ && active_rt_ != 0) {
            slot = (((used_stages >> s) & 1u) != 0u) ? self_copy_slot : 0u;
            single_mip = true;
        } else if (th != 0 && th < textures_.size() && textures_[th].alive && !textures_[th].is_depth_only) {
            slot = textures_[th].desc_slot;
            if (textures_[th].mip_levels <= 1u) single_mip = true;
        }
        const uint8_t mip_mask = single_mip ? 0x20u : (effect_no_aniso ? 0x40u : 0x0u);
        tex_handles[s] = dkMakeTextureHandle(slot, static_cast<uint32_t>(bound_samp_[s] | mip_mask));
    }
    if (!cmd_tex_valid_ || tex_handles != cmd_bound_tex_) {
        cb.bindTextures(DkStage_Fragment, 0, tex_handles);
        cmd_bound_tex_ = tex_handles;
        cmd_tex_valid_ = true;
    }

    const uint32_t layout_key = (static_cast<uint32_t>(layout) << 16) | std::min<uint32_t>(stride, 256u);
    if (cmd_vtx_layout_ != layout_key) {
        cmd_vtx_layout_ = layout_key;
        auto make_attr = [stride](uint32_t off, uint32_t bytes, DkVtxAttribSize sz) -> DkVtxAttribState {
            if (off + bytes <= stride) {
                return DkVtxAttribState{0, 0, off, sz, DkVtxAttribType_Float, 0};
            }
            return DkVtxAttribState{0, 1, 0, sz, DkVtxAttribType_Float, 0};
        };
        if (layout == VertexLayout::Mesh7Vec4) {
            const std::array<DkVtxAttribState, 7> attribs{{
                make_attr(0, 16, DkVtxAttribSize_4x32),
                make_attr(16, 16, DkVtxAttribSize_4x32),
                make_attr(32, 16, DkVtxAttribSize_4x32),
                make_attr(48, 16, DkVtxAttribSize_4x32),
                make_attr(64, 16, DkVtxAttribSize_4x32),
                make_attr(80, 16, DkVtxAttribSize_4x32),
                make_attr(96, 16, DkVtxAttribSize_4x32),
            }};
            cb.bindVtxAttribState(attribs);
        } else if (layout == VertexLayout::Quad4Uv) {
            const std::array<DkVtxAttribState, 7> attribs{{
                make_attr(0, 12, DkVtxAttribSize_3x32),
                make_attr(12, 16, DkVtxAttribSize_4x32),
                make_attr(28, 8, DkVtxAttribSize_2x32),
                make_attr(36, 8, DkVtxAttribSize_2x32),
                make_attr(44, 8, DkVtxAttribSize_2x32),
                make_attr(52, 8, DkVtxAttribSize_2x32),
                make_attr(60, 16, DkVtxAttribSize_4x32),
            }};
            cb.bindVtxAttribState(attribs);
        } else {
            const std::array<DkVtxAttribState, 4> attribs{{
                make_attr(0, 12, DkVtxAttribSize_3x32),
                make_attr(12, 8, DkVtxAttribSize_2x32),
                make_attr(20, 16, DkVtxAttribSize_4x32),
                make_attr(36, 16, DkVtxAttribSize_4x32),
            }};
            cb.bindVtxAttribState(attribs);
        }
    }

    DkPrimitive dk_topo = DkPrimitive_Triangles;
    if (topo == PrimitiveTopology::TriangleStrip) dk_topo = DkPrimitive_TriangleStrip;
    else if (topo == PrimitiveTopology::TriangleFan) dk_topo = DkPrimitive_TriangleFan;
    else if (topo == PrimitiveTopology::LineList) dk_topo = DkPrimitive_Lines;

    cb.bindVtxBuffer(0, vb_addr, vb_sz);
    cb.bindVtxBufferState({DkVtxBufferState{stride, 0}});
    cb.bindIdxBuffer(index_32bit ? DkIdxFormat_Uint32 : DkIdxFormat_Uint16, ib_addr);
    cb.drawIndexed(dk_topo, index_count, 1, start_index, base_vertex, 0);
}

} // namespace zweinx::rhi
