#include "hle/d3d9_hle.hpp"
#include "runtime/recomp_profiler.hpp"
#include "shaders/shader_table.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_set>
#include <vector>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace zweinx::hle {
namespace {

uint32_t arg_u32(runtime::GuestArena& arena, const runtime::GuestCtx& ctx, uint32_t index) {
    return runtime::mem_r32(arena.ptr(runtime::GuestArena::kArenaBase), ctx.esp + 4u + index * 4u);
}

void stdcall_ret(runtime::GuestArena& arena, runtime::GuestCtx& ctx, uint32_t arg_count, uint32_t ret_val) {
    uint8_t* mem = arena.ptr(runtime::GuestArena::kArenaBase);
    (void)runtime::pop32(&ctx, mem);
    ctx.esp += arg_count * 4u;
    ctx.eax = ret_val;
}

uint32_t fnv1a_norm_32(const char* data, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; ++i) {
        const uint8_t b = static_cast<uint8_t>(data[i]);
        if (b > 0x20u) {
            h ^= b;
            h *= 16777619u;
        }
    }
    return h;
}

constexpr uint32_t kD3DFmtDXT1 = 0x31545844u;
constexpr uint32_t kD3DFmtDXT2 = 0x32545844u;
constexpr uint32_t kD3DFmtDXT3 = 0x33545844u;
constexpr uint32_t kD3DFmtDXT4 = 0x34545844u;
constexpr uint32_t kD3DFmtDXT5 = 0x35545844u;

bool is_dxt_format(uint32_t d3d_fmt) {
    return d3d_fmt == kD3DFmtDXT1 || d3d_fmt == kD3DFmtDXT2 || d3d_fmt == kD3DFmtDXT3 ||
           d3d_fmt == kD3DFmtDXT4 || d3d_fmt == kD3DFmtDXT5;
}

bool is_opaque_d3d_format(uint32_t d3d_fmt) {
    switch (d3d_fmt) {
        case 20: // D3DFMT_R8G8B8
        case 22: // D3DFMT_X8R8G8B8
        case 23: // D3DFMT_R5G6B5
        case 24: // D3DFMT_X1R5G5B5
        case 33: // D3DFMT_X8B8G8R8
            return true;
        default:
            return false;
    }
}

uint32_t bytes_per_pixel(uint32_t d3d_fmt) {
    switch (d3d_fmt) {
        case 28: case 50: return 1;                             // A8 / L8
        case 23: case 24: case 25: case 26: case 51: return 2;  // R5G6B5 / X1R5G5B5 / A1R5G5B5 / A4R4G4B4 / A8L8
        case 20: return 3;                                      // R8G8B8
        default: return 4;                                      // A8R8G8B8 / X8R8G8B8 / A8B8G8R8 / X8B8G8R8
    }
}

uint32_t surface_pitch(uint32_t width, uint32_t d3d_fmt) {
    if (is_dxt_format(d3d_fmt)) {
        const uint32_t bw = (width + 3u) / 4u;
        return bw * (d3d_fmt == kD3DFmtDXT1 ? 8u : 16u);
    }
    return width * bytes_per_pixel(d3d_fmt);
}

uint32_t surface_byte_size(uint32_t width, uint32_t height, uint32_t d3d_fmt) {
    if (is_dxt_format(d3d_fmt)) {
        return ((height + 3u) / 4u) * surface_pitch(width, d3d_fmt);
    }
    return height * surface_pitch(width, d3d_fmt);
}

void decode_dxt_block_color(const uint8_t* blk, uint8_t colors[4][4], bool dxt1_alpha) {
    const uint16_t c0 = static_cast<uint16_t>(blk[0] | (blk[1] << 8));
    const uint16_t c1 = static_cast<uint16_t>(blk[2] | (blk[3] << 8));
    auto unpack565 = [](uint16_t c, uint8_t out[4]) {
        const uint8_t r = static_cast<uint8_t>((c >> 11) & 31u);
        const uint8_t g = static_cast<uint8_t>((c >> 5) & 63u);
        const uint8_t b = static_cast<uint8_t>(c & 31u);
        out[0] = static_cast<uint8_t>((r << 3) | (r >> 2));
        out[1] = static_cast<uint8_t>((g << 2) | (g >> 4));
        out[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
        out[3] = 255u;
    };
    unpack565(c0, colors[0]);
    unpack565(c1, colors[1]);
    if (!dxt1_alpha || c0 > c1) {
        for (int i = 0; i < 3; ++i) {
            colors[2][i] = static_cast<uint8_t>((2u * colors[0][i] + colors[1][i] + 1u) / 3u);
            colors[3][i] = static_cast<uint8_t>((colors[0][i] + 2u * colors[1][i] + 1u) / 3u);
        }
        colors[2][3] = 255u;
        colors[3][3] = 255u;
    } else {
        for (int i = 0; i < 3; ++i) {
            colors[2][i] = static_cast<uint8_t>((colors[0][i] + colors[1][i]) / 2u);
            colors[3][i] = 0u;
        }
        colors[2][3] = 255u;
        colors[3][3] = 0u;
    }
}

void decode_dxt_surface(const uint8_t* src, uint32_t w, uint32_t h, uint32_t d3d_fmt, uint8_t* rgba) {
    const uint32_t bw = (w + 3u) / 4u;
    const uint32_t bh = (h + 3u) / 4u;
    const bool is_dxt1 = (d3d_fmt == kD3DFmtDXT1);
    const bool is_dxt3 = (d3d_fmt == kD3DFmtDXT2 || d3d_fmt == kD3DFmtDXT3);
    const uint32_t block_bytes = is_dxt1 ? 8u : 16u;

    for (uint32_t by = 0; by < bh; ++by) {
        for (uint32_t bx = 0; bx < bw; ++bx) {
            const uint8_t* blk = src + (static_cast<size_t>(by) * bw + bx) * block_bytes;
            const uint8_t* cblk = is_dxt1 ? blk : (blk + 8);
            uint8_t colors[4][4];
            decode_dxt_block_color(cblk, colors, is_dxt1);
            uint32_t cbits = 0;
            std::memcpy(&cbits, cblk + 4, 4);

            uint8_t alphas[8]{};
            uint64_t abits = 0;
            if (!is_dxt1 && !is_dxt3) {
                alphas[0] = blk[0];
                alphas[1] = blk[1];
                if (alphas[0] > alphas[1]) {
                    for (int i = 1; i <= 6; ++i) {
                        alphas[i + 1] = static_cast<uint8_t>(((7 - i) * alphas[0] + i * alphas[1] + 3) / 7);
                    }
                } else {
                    for (int i = 1; i <= 4; ++i) {
                        alphas[i + 1] = static_cast<uint8_t>(((5 - i) * alphas[0] + i * alphas[1] + 2) / 5);
                    }
                    alphas[6] = 0u;
                    alphas[7] = 255u;
                }
                for (int i = 0; i < 6; ++i) abits |= static_cast<uint64_t>(blk[2 + i]) << (i * 8);
            }

            for (uint32_t py = 0; py < 4; ++py) {
                const uint32_t y = by * 4u + py;
                if (y >= h) continue;
                for (uint32_t px = 0; px < 4; ++px) {
                    const uint32_t x = bx * 4u + px;
                    if (x >= w) continue;
                    const uint32_t pi = py * 4u + px;
                    const uint32_t ci = (cbits >> (pi * 2u)) & 3u;
                    const size_t dst_off = (static_cast<size_t>(y) * w + x) * 4u;
                    rgba[dst_off + 0] = colors[ci][0];
                    rgba[dst_off + 1] = colors[ci][1];
                    rgba[dst_off + 2] = colors[ci][2];
                    if (is_dxt1) {
                        rgba[dst_off + 3] = colors[ci][3];
                    } else if (is_dxt3) {
                        const uint8_t a4 = (blk[pi / 2u] >> ((pi & 1u) * 4u)) & 0x0fu;
                        rgba[dst_off + 3] = static_cast<uint8_t>(a4 * 17u);
                    } else {
                        const uint32_t ai = static_cast<uint32_t>((abits >> (pi * 3u)) & 7u);
                        rgba[dst_off + 3] = alphas[ai];
                    }
                }
            }
        }
    }
}

uint32_t prim_to_vert_count(uint32_t prim_type, uint32_t prim_count) {
    switch (prim_type) {
        case 2: return prim_count * 2u; // D3DPT_LINELIST
        case 3: return prim_count + 1u; // D3DPT_LINESTRIP
        case 4: return prim_count * 3u; // D3DPT_TRIANGLELIST
        case 5: return prim_count + 2u; // D3DPT_TRIANGLESTRIP
        case 6: return prim_count + 2u; // D3DPT_TRIANGLEFAN
        default: return prim_count * 3u;
    }
}

void mat4_mul_row(const float a[16], const float b[16], float out[16]) {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            out[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c] + a[r * 4 + 1] * b[1 * 4 + c] +
                             a[r * 4 + 2] * b[2 * 4 + c] + a[r * 4 + 3] * b[3 * 4 + c];
        }
    }
}

} // namespace

D3D9Hle::D3D9Hle(runtime::GuestArena& arena, rhi::Backend* rhi_backend)
    : arena_(arena), rhi_(rhi_backend) {
    objects_.reserve(2048);
    objects_.emplace_back(); // slot 0 sentinel
    stub_table_.reserve(512);
    render_states_.fill(0u);
    render_states_[7] = 1u;           // D3DRS_ZENABLE
    render_states_[14] = 1u;          // D3DRS_ZWRITEENABLE
    render_states_[19] = 2u;          // D3DRS_SRCBLEND = ONE
    render_states_[20] = 1u;          // D3DRS_DESTBLEND = ZERO
    render_states_[22] = 3u;          // D3DRS_CULLMODE = CCW
    render_states_[23] = 4u;          // D3DRS_ZFUNC = LESSEQUAL
    render_states_[25] = 8u;          // D3DRS_ALPHAFUNC = ALWAYS
    render_states_[60] = 0xffffffffu; // D3DRS_TEXTUREFACTOR
    render_states_[168] = 0xfu;       // D3DRS_COLORWRITEENABLE
    render_states_[171] = 1u;         // D3DRS_BLENDOP = ADD

    for (auto& st : tss_) st.fill(0u);
    tss_[0][1] = 4u; // COLOROP = MODULATE
    tss_[0][2] = 2u; // COLORARG1 = TEXTURE
    tss_[0][3] = 0u; // COLORARG2 = DIFFUSE
    tss_[0][4] = 2u; // ALPHAOP = SELECTARG1
    tss_[0][5] = 2u; // ALPHAARG1 = TEXTURE
    tss_[0][6] = 0u; // ALPHAARG2 = DIFFUSE
    for (size_t s = 1; s < tss_.size(); ++s) {
        tss_[s][1] = 1u; // COLOROP = DISABLE
        tss_[s][2] = 2u; // COLORARG1 = TEXTURE
        tss_[s][3] = 1u; // COLORARG2 = CURRENT
        tss_[s][4] = 1u; // ALPHAOP = DISABLE
        tss_[s][5] = 2u; // ALPHAARG1 = TEXTURE
        tss_[s][6] = 1u; // ALPHAARG2 = CURRENT
    }
    for (auto& ss : sampler_states_) {
        ss.fill(0u);
        ss[1] = 1u; // ADDRESSU = WRAP
        ss[2] = 1u; // ADDRESSV = WRAP
        ss[5] = 2u; // MAGFILTER = LINEAR
        ss[6] = 2u; // MINFILTER = LINEAR
        ss[7] = 2u; // MIPFILTER = LINEAR
    }

    vs_has_ot1_.fill(false);
    vs_has_ofog_.fill(false);
    for (size_t i = 0; i < zweinx::shaders::kEmbeddedShaderCount; ++i) {
        const auto& e = zweinx::shaders::kEmbeddedShaders[i];
        if (e.is_vert && e.id < vs_has_ot1_.size()) {
            vs_has_ot1_[e.id] = (std::strstr(e.glsl, "out vec4 v_oT1;") != nullptr);
            vs_has_ofog_[e.id] = (std::strstr(e.glsl, "out float v_oFog;") != nullptr);
        }
    }
}

D3D9Hle::ComObject* D3D9Hle::lookup_obj(uint32_t va) {
    if (va == 0 || !arena_.in_bounds(va, 8)) return nullptr;
    const uint32_t id = runtime::mem_r32(arena_.ptr(runtime::GuestArena::kArenaBase), va + 4u);
    if (id == 0 || id >= objects_.size()) return nullptr;
    ComObject& o = objects_[id];
    return (o.alive && o.guest_va == va) ? &o : nullptr;
}

D3D9Hle::ComObject& D3D9Hle::resolve_surface_target(ComObject& obj) {
    if (obj.parent_tex_va) {
        if (ComObject* p = lookup_obj(obj.parent_tex_va)) return *p;
    }
    return obj;
}

void D3D9Hle::downgrade_bcn_to_rgba8(ComObject& target) {
    if (target.fmt != rhi::TextureFormat::DXT1 &&
        target.fmt != rhi::TextureFormat::DXT3 &&
        target.fmt != rhi::TextureFormat::DXT5) {
        return;
    }
    const uint32_t old_handle = target.rhi_handle;
    target.fmt = rhi::TextureFormat::RGBA8;
    if (rhi_ && old_handle != 0) {
        rhi_->destroy_texture(old_handle);
        target.rhi_handle = rhi_->create_texture(target.width, target.height, rhi::TextureFormat::RGBA8, false);
        for (auto& o : objects_) {
            if (o.alive && o.parent_tex_va == target.guest_va) {
                o.rhi_handle = target.rhi_handle;
                o.fmt = rhi::TextureFormat::RGBA8;
            }
        }
        for (uint32_t st = 0; st < bound_tex_va_.size(); ++st) {
            if (bound_tex_va_[st] == target.guest_va) {
                rhi_->bind_texture(st, target.rhi_handle);
            }
        }
    }
}

void D3D9Hle::adopt_astc_texture(uint32_t src_va, uint32_t dst_va) {
    ComObject* s = lookup_obj(src_va);
    ComObject* d = lookup_obj(dst_va);
    if (!s || !d || s->fmt != rhi::TextureFormat::ASTC_4x4 || s->rhi_handle == 0u) return;
    const uint32_t root_va = s->parent_tex_va ? s->parent_tex_va : s->guest_va;
    if (root_va == d->guest_va || d->parent_tex_va == root_va) return;

    if (d->parent_tex_va != 0u) {
        const uint32_t old_parent = d->parent_tex_va;
        d->parent_tex_va = 0u;
        d->rhi_handle = 0u;
        release_com_object(old_parent);
        d = lookup_obj(dst_va);
        if (!d) return;
    } else if (rhi_ && d->rhi_handle != 0u) {
        rhi_->destroy_texture(d->rhi_handle);
        d->rhi_handle = 0u;
    }

    ComObject* root = lookup_obj(root_va);
    if (!root || root->rhi_handle == 0u) return;
    ++root->ref_count;
    d->parent_tex_va = root_va;
    d->rhi_handle = root->rhi_handle;
    d->fmt = root->fmt;
    d->d3d_fmt = root->d3d_fmt;
    d->width = root->width;
    d->height = root->height;
    d->byte_size = root->byte_size;
    d->rgba_cache.clear();
    d->dxt_cache.clear();
    for (auto& o : objects_) {
        if (o.alive && o.parent_tex_va == d->guest_va) {
            o.rhi_handle = d->rhi_handle;
            o.fmt = d->fmt;
        }
    }
    if (rhi_) {
        for (uint32_t st = 0; st < bound_tex_va_.size(); ++st) {
            if (bound_tex_va_[st] == d->guest_va) {
                rhi_->bind_texture(st, d->rhi_handle);
            }
        }
    }
}

uint32_t D3D9Hle::vtable_for(ComKind kind, uint32_t slots) {
    const auto key = static_cast<uint8_t>(kind);
    auto it = vtables_.find(key);
    if (it != vtables_.end()) return it->second;

    const uint32_t vt_va = arena_.guest_heap_alloc(slots * 4u, 16);
    if (vt_va == 0) return 0;
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    for (uint32_t i = 0; i < slots; ++i) {
        const uint32_t stub = next_stub_va_;
        next_stub_va_ += 4u;
        stub_table_.emplace_back(kind, i);
        runtime::mem_w32(mem, vt_va + i * 4u, stub);
    }
    vtables_[key] = vt_va;
    return vt_va;
}

uint32_t D3D9Hle::alloc_com_object(ComKind kind, uint32_t vtable_slots) {
    const uint32_t vt_va = vtable_for(kind, vtable_slots);
    if (vt_va == 0) return 0;
    const uint32_t obj_va = arena_.guest_heap_alloc(16, 16);
    if (obj_va == 0) return 0;
    uint32_t id = 0;
    if (!free_obj_ids_.empty()) {
        id = free_obj_ids_.back();
        free_obj_ids_.pop_back();
    } else {
        id = static_cast<uint32_t>(objects_.size());
        objects_.emplace_back();
    }
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    runtime::mem_w32(mem, obj_va, vt_va);
    runtime::mem_w32(mem, obj_va + 4u, id);

    ComObject& obj = objects_[id];
    obj = ComObject{};
    obj.kind = kind;
    obj.alive = true;
    obj.obj_id = id;
    obj.ref_count = 1;
    obj.guest_va = obj_va;
    return obj_va;
}

uint32_t D3D9Hle::release_com_object(uint32_t va) {
    if (va == 0 || va == backbuffer_va_ || va == depthbuffer_va_) return 1;
    ComObject* o = lookup_obj(va);
    if (!o) return 0;
    if (o->kind == ComKind::IDirect3D9 || o->kind == ComKind::IDirect3DDevice9) {
        return o->ref_count;
    }
    if (o->ref_count > 1u) {
        return --o->ref_count;
    }
    const uint32_t id = o->obj_id;
    const ComKind kind = o->kind;
    const uint32_t rhi_handle = o->rhi_handle;
    const uint32_t staging_va = o->staging_va;
    const uint32_t parent_tex_va = o->parent_tex_va;
    o->alive = false;
    o->guest_va = 0;
    o->rgba_cache.clear();
    o->rgba_cache.shrink_to_fit();
    o->dxt_cache.clear();
    o->dxt_cache.shrink_to_fit();
    if (arena_.in_bounds(va, 8)) {
        runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), va + 4u, 0u);
    }
    free_obj_ids_.push_back(id);

    for (uint32_t& b : bound_tex_va_) {
        if (b == va) b = 0;
    }
    if (active_rt_surf_va_ == va) {
        active_rt_surf_va_ = backbuffer_va_;
        rendering_to_texture_ = false;
    }
    if (active_ds_surf_va_ == va) {
        active_ds_surf_va_ = depthbuffer_va_;
    }
    if (rhi_handle != 0) {
        if (bound_vb_ == rhi_handle) bound_vb_ = 0;
        if (bound_ib_ == rhi_handle) {
            bound_ib_ = 0;
            bound_ib_32bit_ = false;
        }
    }
    if (staging_va != 0) {
        arena_.guest_heap_free(staging_va);
    }
    arena_.guest_heap_free(va);

    if (parent_tex_va != 0) {
        release_com_object(parent_tex_va);
    } else if (rhi_ && rhi_handle != 0) {
        if (kind == ComKind::IDirect3DTexture9 || kind == ComKind::IDirect3DSurface9) {
            rhi_->destroy_texture(rhi_handle);
        } else if (kind == ComKind::IDirect3DVertexBuffer9 || kind == ComKind::IDirect3DIndexBuffer9) {
            rhi_->destroy_buffer(rhi_handle);
        }
    }
    return 0;
}

void D3D9Hle::fill_device_caps(uint32_t pcaps) {
    if (!arena_.in_bounds(pcaps, 304)) return;
    std::memset(arena_.ptr(pcaps), 0, 304);
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    // Exact 32-bit x86 D3DCAPS9 layout (d3d9caps.h, sizeof == 304 bytes).
    runtime::mem_w32(mem, pcaps + 0x00, 1u);          // DeviceType = D3DDEVTYPE_HAL
    runtime::mem_w32(mem, pcaps + 0x08, 0x00020000u); // Caps
    runtime::mem_w32(mem, pcaps + 0x0c, 0x60020000u); // Caps2
    runtime::mem_w32(mem, pcaps + 0x10, 0x00000320u); // Caps3
    runtime::mem_w32(mem, pcaps + 0x14, 0x8000000fu); // PresentationIntervals
    runtime::mem_w32(mem, pcaps + 0x18, 1u);          // CursorCaps
    runtime::mem_w32(mem, pcaps + 0x1c, 0x001bbee0u); // DevCaps (HW T&L, DrawPrimitives2, etc.)
    runtime::mem_w32(mem, pcaps + 0x20, 0x001fccf2u); // PrimitiveMiscCaps
    runtime::mem_w32(mem, pcaps + 0x24, 0x07732191u); // RasterCaps
    runtime::mem_w32(mem, pcaps + 0x28, 0xffu);       // ZCmpCaps
    runtime::mem_w32(mem, pcaps + 0x2c, 0x3fffu);     // SrcBlendCaps
    runtime::mem_w32(mem, pcaps + 0x30, 0x3fffu);     // DestBlendCaps
    runtime::mem_w32(mem, pcaps + 0x34, 0xffu);       // AlphaCmpCaps
    runtime::mem_w32(mem, pcaps + 0x38, 0x00084208u); // ShadeCaps
    runtime::mem_w32(mem, pcaps + 0x3c, 0x0001ecc5u); // TextureCaps
    runtime::mem_w32(mem, pcaps + 0x40, 0x03030700u); // TextureFilterCaps
    runtime::mem_w32(mem, pcaps + 0x44, 0x03030700u); // CubeTextureFilterCaps
    runtime::mem_w32(mem, pcaps + 0x48, 0x03030700u); // VolumeTextureFilterCaps
    runtime::mem_w32(mem, pcaps + 0x4c, 0x3fu);       // TextureAddressCaps
    runtime::mem_w32(mem, pcaps + 0x50, 0x3fu);       // VolumeTextureAddressCaps
    runtime::mem_w32(mem, pcaps + 0x54, 0x1fu);       // LineCaps
    runtime::mem_w32(mem, pcaps + 0x58, 4096u);       // MaxTextureWidth
    runtime::mem_w32(mem, pcaps + 0x5c, 4096u);       // MaxTextureHeight
    runtime::mem_w32(mem, pcaps + 0x60, 256u);        // MaxVolumeExtent
    runtime::mem_w32(mem, pcaps + 0x64, 8192u);       // MaxTextureRepeat
    runtime::mem_w32(mem, pcaps + 0x68, 4096u);       // MaxTextureAspectRatio
    runtime::mem_w32(mem, pcaps + 0x6c, 16u);         // MaxAnisotropy
    runtime::mem_wf32(mem, pcaps + 0x70, 1e10f);      // MaxVertexW
    runtime::mem_wf32(mem, pcaps + 0x74, -8192.0f);   // GuardBandLeft
    runtime::mem_wf32(mem, pcaps + 0x78, -8192.0f);   // GuardBandTop
    runtime::mem_wf32(mem, pcaps + 0x7c, 8192.0f);    // GuardBandRight
    runtime::mem_wf32(mem, pcaps + 0x80, 8192.0f);    // GuardBandBottom
    runtime::mem_w32(mem, pcaps + 0x88, 0xffu);       // StencilCaps
    runtime::mem_w32(mem, pcaps + 0x8c, 0x00100008u); // FVFCaps
    runtime::mem_w32(mem, pcaps + 0x90, 0x03ffffffu); // TextureOpCaps
    runtime::mem_w32(mem, pcaps + 0x94, 8u);          // MaxTextureBlendStages
    runtime::mem_w32(mem, pcaps + 0x98, 8u);          // MaxSimultaneousTextures
    runtime::mem_w32(mem, pcaps + 0x9c, 0x0000017bu); // VertexProcessingCaps
    runtime::mem_w32(mem, pcaps + 0xa0, 8u);          // MaxActiveLights
    runtime::mem_w32(mem, pcaps + 0xa4, 6u);          // MaxUserClipPlanes
    runtime::mem_w32(mem, pcaps + 0xa8, 4u);          // MaxVertexBlendMatrices
    runtime::mem_w32(mem, pcaps + 0xac, 255u);        // MaxVertexBlendMatrixIndex
    runtime::mem_wf32(mem, pcaps + 0xb0, 64.0f);      // MaxPointSize
    runtime::mem_w32(mem, pcaps + 0xb4, 1048575u);    // MaxPrimitiveCount
    runtime::mem_w32(mem, pcaps + 0xb8, 1048575u);    // MaxVertexIndex
    runtime::mem_w32(mem, pcaps + 0xbc, 16u);         // MaxStreams
    runtime::mem_w32(mem, pcaps + 0xc0, 256u);        // MaxStreamStride
    runtime::mem_w32(mem, pcaps + 0xc4, 0xfffe0200u); // VertexShaderVersion 2.0
    runtime::mem_w32(mem, pcaps + 0xc8, 256u);        // MaxVertexShaderConst
    runtime::mem_w32(mem, pcaps + 0xcc, 0xffff0200u); // PixelShaderVersion 2.0
    runtime::mem_wf32(mem, pcaps + 0xd0, 65504.0f);   // PixelShader1xMaxValue
    runtime::mem_w32(mem, pcaps + 0xd4, 0x51u);       // DevCaps2
    runtime::mem_w32(mem, pcaps + 0xf0, 4u);          // NumSimultaneousRTs
    runtime::mem_w32(mem, pcaps + 0xf8, 1u);          // VS20Caps.Caps
    runtime::mem_w32(mem, pcaps + 0xfc, 24u);         // VS20Caps.DynamicFlowControlDepth
    runtime::mem_w32(mem, pcaps + 0x100, 32u);        // VS20Caps.NumTemps
    runtime::mem_w32(mem, pcaps + 0x104, 4u);         // VS20Caps.StaticFlowControlDepth
    runtime::mem_w32(mem, pcaps + 0x108, 1u);         // PS20Caps.Caps
    runtime::mem_w32(mem, pcaps + 0x10c, 24u);        // PS20Caps.DynamicFlowControlDepth
    runtime::mem_w32(mem, pcaps + 0x110, 32u);        // PS20Caps.NumTemps
    runtime::mem_w32(mem, pcaps + 0x114, 4u);         // PS20Caps.StaticFlowControlDepth
    runtime::mem_w32(mem, pcaps + 0x118, 512u);       // PS20Caps.NumInstructionSlots
    runtime::mem_w32(mem, pcaps + 0x120, 0x03030700u);// VertexTextureFilterCaps
    runtime::mem_w32(mem, pcaps + 0x124, 65535u);     // MaxVShaderInstructionsExecuted
    runtime::mem_w32(mem, pcaps + 0x128, 65535u);     // MaxPShaderInstructionsExecuted
    runtime::mem_w32(mem, pcaps + 0x12c, 512u);       // MaxVertexShader30InstructionSlots
}

uint32_t D3D9Hle::acquire_tex_staging(uint32_t byte_size) {
    const uint32_t idx = staging_slot_ & 1u;
    ++staging_slot_;
    if (byte_size > shared_tex_staging_cap_[idx]) {
        if (shared_tex_staging_va_[idx] != 0) {
            arena_.guest_heap_free(shared_tex_staging_va_[idx]);
            shared_tex_staging_va_[idx] = 0;
            shared_tex_staging_cap_[idx] = 0;
        }
        const uint32_t cap = std::max(byte_size, 16u * 1024u * 1024u);
        shared_tex_staging_va_[idx] = arena_.guest_heap_alloc(cap, 4096);
        shared_tex_staging_cap_[idx] = shared_tex_staging_va_[idx] ? cap : 0;
    }
    return shared_tex_staging_va_[idx];
}

bool D3D9Hle::lock_rect_common(ComObject& obj, uint32_t locked_rect_va, uint32_t rect_va) {
    ComObject& target = resolve_surface_target(obj);
    const uint32_t pitch = surface_pitch(target.width, target.d3d_fmt);
    if (target.has_readback_data && target.staging_va && arena_.in_bounds(target.staging_va, target.byte_size)) {
        target.lock_staging_va = target.staging_va;
    } else {
        target.lock_staging_va = acquire_tex_staging(target.byte_size);
    }
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    if (!target.lock_staging_va || !arena_.in_bounds(target.lock_staging_va, target.byte_size)) {
        if (arena_.in_bounds(locked_rect_va, 8)) {
            runtime::mem_w32(mem, locked_rect_va + 0, 0u);
            runtime::mem_w32(mem, locked_rect_va + 4, 0u);
        }
        return false;
    }
    uint32_t lx = 0, ly = 0, lw = target.width, lh = target.height;
    if (rect_va != 0 && arena_.in_bounds(rect_va, 16)) {
        const int32_t l = std::clamp<int32_t>(static_cast<int32_t>(runtime::mem_r32(mem, rect_va + 0)), 0, static_cast<int32_t>(target.width));
        const int32_t t = std::clamp<int32_t>(static_cast<int32_t>(runtime::mem_r32(mem, rect_va + 4)), 0, static_cast<int32_t>(target.height));
        const int32_t r = std::clamp<int32_t>(static_cast<int32_t>(runtime::mem_r32(mem, rect_va + 8)), l, static_cast<int32_t>(target.width));
        const int32_t b = std::clamp<int32_t>(static_cast<int32_t>(runtime::mem_r32(mem, rect_va + 12)), t, static_cast<int32_t>(target.height));
        lx = static_cast<uint32_t>(l);
        ly = static_cast<uint32_t>(t);
        lw = static_cast<uint32_t>(r - l);
        lh = static_cast<uint32_t>(b - t);
    }
    target.lock_x = lx;
    target.lock_y = ly;
    target.lock_w = lw;
    target.lock_h = lh;
    if (arena_.in_bounds(locked_rect_va, 8)) {
        runtime::mem_w32(mem, locked_rect_va + 0, pitch);
        const uint32_t byte_off = is_dxt_format(target.d3d_fmt)
            ? ((ly / 4u) * pitch + (lx / 4u) * (target.d3d_fmt == kD3DFmtDXT1 ? 8u : 16u))
            : (ly * pitch + lx * bytes_per_pixel(target.d3d_fmt));
        runtime::mem_w32(mem, locked_rect_va + 4, target.lock_staging_va + byte_off);
    }
    return true;
}

void D3D9Hle::upload_texture_converted(ComObject& obj) {
    ComObject& target = resolve_surface_target(obj);
    const uint32_t staging_va = target.lock_staging_va ? target.lock_staging_va : target.staging_va;
    if (!arena_.in_bounds(staging_va, target.byte_size) || target.width == 0 || target.height == 0) return;
    const uint8_t* src = arena_.ptr(staging_va);
    const uint32_t lx = (target.lock_w > 0 && target.lock_h > 0) ? target.lock_x : 0u;
    const uint32_t ly = (target.lock_w > 0 && target.lock_h > 0) ? target.lock_y : 0u;
    const uint32_t x_end = (target.lock_w > 0 && target.lock_h > 0) ? std::min(target.width, lx + target.lock_w) : target.width;
    const uint32_t y_end = (target.lock_w > 0 && target.lock_h > 0) ? std::min(target.height, ly + target.lock_h) : target.height;
    const bool is_full_rect = (lx == 0u && ly == 0u && x_end == target.width && y_end == target.height);

    const bool is_hw_bcn = (target.fmt == rhi::TextureFormat::DXT1 ||
                            target.fmt == rhi::TextureFormat::DXT3 ||
                            target.fmt == rhi::TextureFormat::DXT5);
    if (is_hw_bcn) {
        if (is_full_rect) {
            if (rhi_ && target.rhi_handle) {
                rhi_->update_texture(target.rhi_handle, src, target.byte_size);
            }
            return;
        }
        // Premise-collapse fail-safe: partial lock on BCn downgrades this texture cleanly to RGBA8.
        downgrade_bcn_to_rgba8(target);
    }

    if ((target.is_sysmem || target.rhi_handle == 0) && is_dxt_format(target.d3d_fmt) && is_full_rect) {
        target.dxt_cache.assign(src, src + target.byte_size);
        target.rgba_cache.clear();
        return;
    }

    const size_t pixels = static_cast<size_t>(target.width) * target.height;
    const bool keep_cache = target.is_sysmem || target.rhi_handle == 0 || !is_full_rect || !target.rgba_cache.empty();
    std::vector<uint8_t>& rgba = keep_cache ? target.rgba_cache : tex_upload_scratch_;
    if (rgba.size() != pixels * 4u) {
        if (keep_cache) {
            rgba.assign(pixels * 4u, 0);
        } else {
            rgba.resize(pixels * 4u);
        }
    }

    if (is_dxt_format(target.d3d_fmt)) {
        decode_dxt_surface(src, target.width, target.height, target.d3d_fmt, rgba.data());
    } else {
        const uint32_t bpp = bytes_per_pixel(target.d3d_fmt);
        const uint32_t pitch = target.width * bpp;
        const uint32_t fmt = target.d3d_fmt;
        if (fmt == 21 || fmt == 22) { // A8R8G8B8 / X8R8G8B8 (BGRA -> RGBA)
            const bool opaque = (fmt == 22);
            for (uint32_t y = ly; y < y_end; ++y) {
                const uint8_t* sp = src + static_cast<size_t>(y) * pitch + static_cast<size_t>(lx) * 4u;
                uint8_t* dp = rgba.data() + (static_cast<size_t>(y) * target.width + lx) * 4u;
                for (uint32_t x = lx; x < x_end; ++x, sp += 4, dp += 4) {
                    dp[0] = sp[2]; dp[1] = sp[1]; dp[2] = sp[0]; dp[3] = opaque ? 255u : sp[3];
                }
            }
        } else if (fmt == 23) { // R5G6B5
            for (uint32_t y = ly; y < y_end; ++y) {
                const uint8_t* sp = src + static_cast<size_t>(y) * pitch + static_cast<size_t>(lx) * 2u;
                uint8_t* dp = rgba.data() + (static_cast<size_t>(y) * target.width + lx) * 4u;
                for (uint32_t x = lx; x < x_end; ++x, sp += 2, dp += 4) {
                    const uint16_t p = static_cast<uint16_t>(sp[0] | (sp[1] << 8));
                    const uint8_t r = static_cast<uint8_t>((p >> 11) & 31u);
                    const uint8_t g = static_cast<uint8_t>((p >> 5) & 63u);
                    const uint8_t b = static_cast<uint8_t>(p & 31u);
                    dp[0] = static_cast<uint8_t>((r << 3) | (r >> 2));
                    dp[1] = static_cast<uint8_t>((g << 2) | (g >> 4));
                    dp[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
                    dp[3] = 255u;
                }
            }
        } else if (fmt == 24 || fmt == 25) { // X1R5G5B5 / A1R5G5B5
            const bool opaque = (fmt == 24);
            for (uint32_t y = ly; y < y_end; ++y) {
                const uint8_t* sp = src + static_cast<size_t>(y) * pitch + static_cast<size_t>(lx) * 2u;
                uint8_t* dp = rgba.data() + (static_cast<size_t>(y) * target.width + lx) * 4u;
                for (uint32_t x = lx; x < x_end; ++x, sp += 2, dp += 4) {
                    const uint16_t p = static_cast<uint16_t>(sp[0] | (sp[1] << 8));
                    const uint8_t r = static_cast<uint8_t>((p >> 10) & 31u);
                    const uint8_t g = static_cast<uint8_t>((p >> 5) & 31u);
                    const uint8_t b = static_cast<uint8_t>(p & 31u);
                    dp[0] = static_cast<uint8_t>((r << 3) | (r >> 2));
                    dp[1] = static_cast<uint8_t>((g << 3) | (g >> 2));
                    dp[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
                    dp[3] = (opaque || (p & 0x8000u)) ? 255u : 0u;
                }
            }
        } else if (fmt == 26) { // A4R4G4B4
            for (uint32_t y = ly; y < y_end; ++y) {
                const uint8_t* sp = src + static_cast<size_t>(y) * pitch + static_cast<size_t>(lx) * 2u;
                uint8_t* dp = rgba.data() + (static_cast<size_t>(y) * target.width + lx) * 4u;
                for (uint32_t x = lx; x < x_end; ++x, sp += 2, dp += 4) {
                    const uint16_t p = static_cast<uint16_t>(sp[0] | (sp[1] << 8));
                    dp[0] = static_cast<uint8_t>(((p >> 8) & 15u) * 17u);
                    dp[1] = static_cast<uint8_t>(((p >> 4) & 15u) * 17u);
                    dp[2] = static_cast<uint8_t>((p & 15u) * 17u);
                    dp[3] = static_cast<uint8_t>(((p >> 12) & 15u) * 17u);
                }
            }
        } else if (fmt == 32 || fmt == 33) { // A8B8G8R8 / X8B8G8R8 (RGBA)
            const bool opaque = (fmt == 33);
            for (uint32_t y = ly; y < y_end; ++y) {
                const uint8_t* sp = src + static_cast<size_t>(y) * pitch + static_cast<size_t>(lx) * 4u;
                uint8_t* dp = rgba.data() + (static_cast<size_t>(y) * target.width + lx) * 4u;
                if (!opaque) {
                    std::memcpy(dp, sp, static_cast<size_t>(x_end - lx) * 4u);
                } else {
                    for (uint32_t x = lx; x < x_end; ++x, sp += 4, dp += 4) {
                        dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255u;
                    }
                }
            }
        } else if (fmt == 20) { // R8G8B8 (BGR)
            for (uint32_t y = ly; y < y_end; ++y) {
                const uint8_t* sp = src + static_cast<size_t>(y) * pitch + static_cast<size_t>(lx) * 3u;
                uint8_t* dp = rgba.data() + (static_cast<size_t>(y) * target.width + lx) * 4u;
                for (uint32_t x = lx; x < x_end; ++x, sp += 3, dp += 4) {
                    dp[0] = sp[2]; dp[1] = sp[1]; dp[2] = sp[0]; dp[3] = 255u;
                }
            }
        } else if (fmt == 28) { // A8
            for (uint32_t y = ly; y < y_end; ++y) {
                const uint8_t* sp = src + static_cast<size_t>(y) * pitch + lx;
                uint8_t* dp = rgba.data() + (static_cast<size_t>(y) * target.width + lx) * 4u;
                for (uint32_t x = lx; x < x_end; ++x, ++sp, dp += 4) {
                    dp[0] = 255u; dp[1] = 255u; dp[2] = 255u; dp[3] = sp[0];
                }
            }
        } else if (fmt == 50) { // L8
            for (uint32_t y = ly; y < y_end; ++y) {
                const uint8_t* sp = src + static_cast<size_t>(y) * pitch + lx;
                uint8_t* dp = rgba.data() + (static_cast<size_t>(y) * target.width + lx) * 4u;
                for (uint32_t x = lx; x < x_end; ++x, ++sp, dp += 4) {
                    dp[0] = sp[0]; dp[1] = sp[0]; dp[2] = sp[0]; dp[3] = 255u;
                }
            }
        } else if (fmt == 51) { // A8L8
            for (uint32_t y = ly; y < y_end; ++y) {
                const uint8_t* sp = src + static_cast<size_t>(y) * pitch + static_cast<size_t>(lx) * 2u;
                uint8_t* dp = rgba.data() + (static_cast<size_t>(y) * target.width + lx) * 4u;
                for (uint32_t x = lx; x < x_end; ++x, sp += 2, dp += 4) {
                    dp[0] = sp[0]; dp[1] = sp[0]; dp[2] = sp[0]; dp[3] = sp[1];
                }
            }
        } else {
            static std::unordered_set<uint32_t> warned_fmts;
            if (warned_fmts.insert(fmt).second) {
                std::printf("[D3D9 WARN] Unknown d3d_fmt=%u (0x%08X) %ux%u\n", fmt, fmt, target.width, target.height);
            }
            for (uint32_t y = ly; y < y_end; ++y) {
                const uint8_t* sp = src + static_cast<size_t>(y) * pitch + static_cast<size_t>(lx) * bpp;
                uint8_t* dp = rgba.data() + (static_cast<size_t>(y) * target.width + lx) * 4u;
                for (uint32_t x = lx; x < x_end; ++x, sp += bpp, dp += 4) {
                    dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3];
                }
            }
        }
    }

    if (rhi_ && target.rhi_handle) {
        rhi_->update_texture(target.rhi_handle, rgba.data(), rgba.size());
    }
}

void D3D9Hle::sync_ff_ps_constants() {
    if (!rhi_) return;
    ff_ps_dirty_ = false;

    const uint32_t tfac = render_states_[60];
    const float c12[4] = {
        static_cast<float>((tfac >> 16) & 0xffu) / 255.0f,
        static_cast<float>((tfac >> 8) & 0xffu) / 255.0f,
        static_cast<float>(tfac & 0xffu) / 255.0f,
        static_cast<float>((tfac >> 24) & 0xffu) / 255.0f,
    };

    const bool has_tex0 = (bound_tex_va_[0] != 0u);
    uint32_t s0_cop = tss_[0][1] ? tss_[0][1] : 4u;
    uint32_t s0_carg1 = tss_[0][2] & 0xfu;
    uint32_t s0_carg2 = tss_[0][3] & 0xfu;
    uint32_t s0_aop = tss_[0][4] ? tss_[0][4] : 2u;
    uint32_t s0_aarg1 = tss_[0][5] & 0xfu;
    uint32_t s0_aarg2 = tss_[0][6] & 0xfu;
    if (!has_tex0) {
        if (s0_cop == 2u && s0_carg1 == 2u) s0_cop = 1u;
        else if (s0_cop == 3u && s0_carg2 == 2u) s0_cop = 1u;
        else if (s0_cop == 4u && s0_carg1 == 2u) s0_cop = 3u;
        else if (s0_cop == 4u && s0_carg2 == 2u) s0_cop = 2u;
        if (s0_aop == 2u && s0_aarg1 == 2u) s0_aop = 1u;
        else if (s0_aop == 3u && s0_aarg2 == 2u) s0_aop = 1u;
        else if (s0_aop == 4u && s0_aarg1 == 2u) s0_aop = 3u;
        else if (s0_aop == 4u && s0_aarg2 == 2u) s0_aop = 2u;
    }
    const float c13[4] = {
        static_cast<float>(s0_cop),
        static_cast<float>(s0_aop),
        static_cast<float>(s0_carg1 | (s0_carg2 << 4)),
        static_cast<float>(s0_aarg1 | (s0_aarg2 << 4)),
    };

    const uint32_t fog_argb = render_states_[34];
    const float fog_r = static_cast<float>((fog_argb >> 16) & 0xffu) / 255.0f;
    const float fog_g = static_cast<float>((fog_argb >> 8) & 0xffu) / 255.0f;
    const float fog_b = static_cast<float>(fog_argb & 0xffu) / 255.0f;

    const bool has_vs = (bound_vs_id_ >= 100u && (bound_vs_id_ - 100u) < vs_has_ot1_.size());
    const bool vs_ot1 = has_vs && vs_has_ot1_[bound_vs_id_ - 100u];
    const bool vs_ofog = has_vs && vs_has_ofog_[bound_vs_id_ - 100u];

    const bool has_tex1 = (bound_tex_va_[1] != 0u) && vs_ot1;
    const uint32_t s1_cop = has_tex1 ? tss_[1][1] : 1u;
    const uint32_t s1_aop = has_tex1 ? tss_[1][4] : 1u;
    const bool fog_on = (render_states_[28] != 0u) && vs_ofog;
    const bool spec_on = (render_states_[29] != 0u);
    const uint32_t flags = (fog_on ? 1u : 0u) | (spec_on ? 2u : 0u);
    const uint32_t afunc_code = alpha_test_enabled_ ? alpha_func_ : 0u;

    const float c14[4] = {fog_r, fog_g, fog_b, static_cast<float>(s1_aop)};
    const float c15[4] = {static_cast<float>(afunc_code), static_cast<float>(alpha_ref_) / 255.0f,
                          static_cast<float>(s1_cop), static_cast<float>(flags)};
    const float block[16] = {
        c12[0], c12[1], c12[2], c12[3],
        c13[0], c13[1], c13[2], c13[3],
        c14[0], c14[1], c14[2], c14[3],
        c15[0], c15[1], c15[2], c15[3],
    };
    rhi_->set_ps_constants(16, block, 4);
}

void D3D9Hle::apply_render_target(bool reset_viewport) {
    if (!rhi_) return;
    uint32_t rt_h = 0;
    if (active_rt_surf_va_ != 0 && active_rt_surf_va_ != backbuffer_va_) {
        if (ComObject* rto = lookup_obj(active_rt_surf_va_)) rt_h = rto->rhi_handle;
    }
    uint32_t ds_h = 0;
    if (active_ds_surf_va_ == 0) {
        ds_h = UINT32_MAX;
    } else if (active_ds_surf_va_ != depthbuffer_va_) {
        if (ComObject* dso = lookup_obj(active_ds_surf_va_); dso && dso->is_depth_surface) {
            ds_h = dso->rhi_handle;
        }
    }
    rhi_->set_render_target(rt_h, ds_h);
    if (reset_viewport) {
        current_vp_ = {0.0f, 0.0f, static_cast<float>(active_rt_w_), static_cast<float>(active_rt_h_), 0.0f, 1.0f};
    } else {
        rhi_->set_viewport(current_vp_);
    }
}

void D3D9Hle::ensure_transient_buffers(size_t vb_bytes, size_t ib_bytes) {
    if (!rhi_) return;
    if (vb_bytes > transient_vb_cap_) {
        if (transient_vb_) rhi_->destroy_buffer(transient_vb_);
        transient_vb_cap_ = std::max(vb_bytes, transient_vb_cap_ ? transient_vb_cap_ * 2u : 512u * 1024u);
        transient_vb_ = rhi_->create_buffer(transient_vb_cap_, true, false);
    }
    if (ib_bytes > transient_ib_cap_) {
        if (transient_ib_) rhi_->destroy_buffer(transient_ib_);
        transient_ib_cap_ = std::max(ib_bytes, transient_ib_cap_ ? transient_ib_cap_ * 2u : 128u * 1024u);
        transient_ib_ = rhi_->create_buffer(transient_ib_cap_, true, true);
    }
}

rhi::BufferHandle D3D9Hle::ensure_seq_ib16(uint32_t count) {
    if (!rhi_ || count == 0 || count > 65536u) return 0;
    if (count > seq_ib_16_count_) {
        if (seq_ib_16_) rhi_->destroy_buffer(seq_ib_16_);
        const uint32_t cap = std::min<uint32_t>(65536u, std::max<uint32_t>(count, seq_ib_16_count_ ? seq_ib_16_count_ * 2u : 4096u));
        std::vector<uint16_t> seq(cap);
        for (uint32_t i = 0; i < cap; ++i) seq[i] = static_cast<uint16_t>(i);
        seq_ib_16_ = rhi_->create_buffer(cap * sizeof(uint16_t), false, true);
        rhi_->update_buffer(seq_ib_16_, 0, seq.data(), cap * sizeof(uint16_t));
        seq_ib_16_count_ = cap;
    }
    return seq_ib_16_;
}

void D3D9Hle::transform_ff_pos(float& x, float& y, float& z, bool is_rhw, bool flip_rtt_y) const {
    if (is_rhw) {
        const float vw = current_vp_.width > 0.0f ? current_vp_.width : static_cast<float>(active_rt_w_);
        const float vh = current_vp_.height > 0.0f ? current_vp_.height : static_cast<float>(active_rt_h_);
        // Direct3D 9 places screen pixel (0,0) center at (0.0,0.0); GL/deko3d place it at (0.5,0.5).
        const float sx = x + 0.5f - current_vp_.x;
        const float sy = y + 0.5f - current_vp_.y;
        x = (sx / vw) * 2.0f - 1.0f;
        y = flip_rtt_y ? ((sy / vh) * 2.0f - 1.0f)
                       : (1.0f - (sy / vh) * 2.0f);
        z = std::clamp(z * 2.0f - 1.0f, -1.0f, 1.0f);
        return;
    }
    if (wvp_dirty_) {
        float wv[16];
        mat4_mul_row(transforms_[0].data(), transforms_[1].data(), wv);
        mat4_mul_row(wv, transforms_[2].data(), cached_wvp_.data());
        wvp_dirty_ = false;
    }
    const float* wvp = cached_wvp_.data();
    const float cx = x * wvp[0] + y * wvp[4] + z * wvp[8] + wvp[12];
    const float cy = x * wvp[1] + y * wvp[5] + z * wvp[9] + wvp[13];
    const float cz = x * wvp[2] + y * wvp[6] + z * wvp[10] + wvp[14];
    const float cw = x * wvp[3] + y * wvp[7] + z * wvp[11] + wvp[15];
    const float inv_w = (std::fabs(cw) > 1e-6f) ? (1.0f / cw) : 1.0f;
    x = cx * inv_w;
    y = (flip_rtt_y ? -cy : cy) * inv_w;
    z = std::clamp((cz * inv_w) * 2.0f - 1.0f, -1.0f, 1.0f);
}

uint32_t D3D9Hle::create_d3d9(uint32_t /*sdk_version*/) {
    return alloc_com_object(ComKind::IDirect3D9, 20);
}

uint32_t D3D9Hle::assemble_shader(const char* src, uint32_t src_len, uint32_t out_buf_ptr_va) {
    if (!src || src_len == 0 || !arena_.in_bounds(out_buf_ptr_va, 4)) {
        return 0x80004005u;
    }
    const uint32_t buf_va = alloc_com_object(ComKind::ID3DXBuffer, 8);
    if (buf_va == 0) return 0x8007000Eu;
    ComObject& obj = *lookup_obj(buf_va);
    const uint32_t nh = fnv1a_norm_32(src, src_len);
    uint32_t matched_id = 0;
    for (size_t i = 0; i < zweinx::shaders::kEmbeddedShaderCount; ++i) {
        if (zweinx::shaders::kEmbeddedShaders[i].norm_fnv1a == nh) {
            matched_id = 100u + zweinx::shaders::kEmbeddedShaders[i].id;
            break;
        }
    }
    obj.shader_id = matched_id ? matched_id : nh;
    obj.byte_size = 4;
    obj.staging_va = arena_.guest_heap_alloc(4, 4);
    if (obj.staging_va == 0) {
        release_com_object(buf_va);
        return 0x8007000Eu;
    }
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    runtime::mem_w32(mem, obj.staging_va, obj.shader_id);
    runtime::mem_w32(mem, out_buf_ptr_va, buf_va);
    return 0;
}

namespace {
uint32_t d3d9_com_arg_count(uint8_t kind, uint32_t slot) {
    static constexpr uint8_t kD3D9[17] = {
        3,1,1, 2,1,4,3,5,3, 6,7,7,6,5,4,2,7
    };
    static constexpr uint8_t kDevice[119] = {
        3,1,1, 1,1,1,2,2,3,2,
        4,4,2,3,3,1,2,5,5,3,
        2,4,3,9,10,8,7,7,9,9,
        5,3,3,3,6,4,7,3,3,2,
        2,1,1,7,3,3,3,2,2,2,
        2,3,3,3,3,3,3,3,3,3,
        1,2,2,2,3,3,4,4,4,4,
        2,3,3,2,2,2,2,2,1,2,
        1,4,7,5,9,7,3,2,2,2,
        2,3,2,2,4,4,4,4,4,4,
        5,5,3,3,2,2,3,2,2,4,
        4,4,4,4,4,4,4,2,3
    };
    static constexpr uint8_t kTexture[22] = {
        3,1,1, 2,5,4,2,2,1,1,1, 2,1,1,2,1,1, 3,3,5,2,2
    };
    static constexpr uint8_t kSurface[17] = {
        3,1,1, 2,5,4,2,2,1,1,1, 3,2,4,1,2,2
    };
    static constexpr uint8_t kBuffer[14] = {
        3,1,1, 2,5,4,2,2,1,1,1, 5,1,2
    };
    static constexpr uint8_t kD3dxBuf[5] = {3,1,1,1,1};
    static constexpr uint8_t kShader[5] = {3,1,1,2,3};
    switch (kind) {
        case 1: return slot < 17u ? kD3D9[slot] : 1u;
        case 2: return slot < 119u ? kDevice[slot] : 1u;
        case 3: return slot < 22u ? kTexture[slot] : 1u;
        case 4:
        case 5: return slot < 14u ? kBuffer[slot] : 1u;
        case 6: return slot < 5u ? kD3dxBuf[slot] : 1u;
        case 7: return slot < 17u ? kSurface[slot] : 1u;
        case 8:
        case 9:
        case 10: return slot < 5u ? kShader[slot] : 1u;
        default: return 1u;
    }
}
} // namespace

bool D3D9Hle::dispatch_com_stub(runtime::GuestCtx& ctx, uint32_t stub_va) {
    if (stub_va < kComStubBase || ((stub_va - kComStubBase) & 3u) != 0u) return false;
    const uint32_t sidx = (stub_va - kComStubBase) >> 2;
    if (sidx >= stub_table_.size()) return false;

    const auto [kind, slot] = stub_table_[sidx];
    const uint32_t this_va = arg_u32(arena_, ctx, 0);
    ComObject* obj = lookup_obj(this_va);
    if (!obj) {
        stdcall_ret(arena_, ctx, d3d9_com_arg_count(static_cast<uint8_t>(kind), slot), 0x80004005u);
        return true;
    }
#if defined(__SWITCH__) && defined(ZWEINX_PROFILE_RECOMP)
    const uint64_t t0 = (rhi_ && !(kind == ComKind::IDirect3DDevice9 && slot == 17u)) ? armGetSystemTick() : 0ull;
#endif
    switch (kind) {
        case ComKind::IDirect3D9: handle_d3d9(ctx, *obj, slot); break;
        case ComKind::IDirect3DDevice9: handle_device(ctx, *obj, slot); break;
        case ComKind::IDirect3DTexture9: handle_texture(ctx, *obj, slot); break;
        case ComKind::IDirect3DSurface9: handle_surface(ctx, *obj, slot); break;
        case ComKind::IDirect3DVertexBuffer9: handle_buffer(ctx, *obj, slot, false); break;
        case ComKind::IDirect3DIndexBuffer9: handle_buffer(ctx, *obj, slot, true); break;
        case ComKind::ID3DXBuffer: handle_d3dx_buffer(ctx, *obj, slot); break;
        default: {
            if (slot == 1) {
                stdcall_ret(arena_, ctx, 1, ++obj->ref_count);
            } else if (slot == 2) {
                stdcall_ret(arena_, ctx, 1, release_com_object(this_va));
            } else {
                stdcall_ret(arena_, ctx, d3d9_com_arg_count(static_cast<uint8_t>(kind), slot), 0);
            }
            break;
        }
    }
#if defined(__SWITCH__) && defined(ZWEINX_PROFILE_RECOMP)
    if (t0) rhi_->add_d3d9_cpu_ns(armTicksToNs(armGetSystemTick() - t0));
#endif
    return true;
}

void D3D9Hle::handle_d3d9(runtime::GuestCtx& ctx, ComObject& /*obj*/, uint32_t slot) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 0: stdcall_ret(arena_, ctx, 3, 0x80004002u); return; // QueryInterface
        case 1: case 2: stdcall_ret(arena_, ctx, 1, 1); return;
        case 3: stdcall_ret(arena_, ctx, 2, 0); return; // RegisterSoftwareDevice
        case 4: stdcall_ret(arena_, ctx, 1, 1); return; // GetAdapterCount
        case 5: { // GetAdapterIdentifier
            const uint32_t dst = arg_u32(arena_, ctx, 3);
            if (arena_.in_bounds(dst, 1024)) {
                std::memset(arena_.ptr(dst), 0, 1024);
                std::strncpy(reinterpret_cast<char*>(arena_.ptr(dst)), "ZweiNX Maxwell/GL", 32);
            }
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 6: stdcall_ret(arena_, ctx, 3, 1); return; // GetAdapterModeCount
        case 7: { // EnumAdapterModes(this, Adapter, Format, Mode, pMode)
            const uint32_t pmode = arg_u32(arena_, ctx, 4);
            if (arena_.in_bounds(pmode, 16)) {
                runtime::mem_w32(mem, pmode + 0, screen_w_);
                runtime::mem_w32(mem, pmode + 4, screen_h_);
                runtime::mem_w32(mem, pmode + 8, 60);
                runtime::mem_w32(mem, pmode + 12, 22);
            }
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 8: { // GetAdapterDisplayMode
            const uint32_t pmode = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(pmode, 16)) {
                runtime::mem_w32(mem, pmode + 0, screen_w_);
                runtime::mem_w32(mem, pmode + 4, screen_h_);
                runtime::mem_w32(mem, pmode + 8, 60);
                runtime::mem_w32(mem, pmode + 12, 22);
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 9: stdcall_ret(arena_, ctx, 6, 0); return;  // CheckDeviceType
        case 10: stdcall_ret(arena_, ctx, 7, 0); return; // CheckDeviceFormat
        case 11: stdcall_ret(arena_, ctx, 7, 0); return; // CheckDeviceMultiSampleType
        case 12: stdcall_ret(arena_, ctx, 6, 0); return; // CheckDepthStencilMatch
        case 13: stdcall_ret(arena_, ctx, 5, 0); return; // CheckDeviceFormatConversion
        case 14: fill_device_caps(arg_u32(arena_, ctx, 3)); stdcall_ret(arena_, ctx, 4, 0); return;
        case 15: stdcall_ret(arena_, ctx, 2, 0); return; // GetAdapterMonitor
        case 16: { // CreateDevice
            const uint32_t pp_va = arg_u32(arena_, ctx, 5);
            const uint32_t out_dev_va = arg_u32(arena_, ctx, 6);
            uint32_t w = screen_w_, h = screen_h_;
            if (arena_.in_bounds(pp_va, 8)) {
                const uint32_t pw = runtime::mem_r32(mem, pp_va);
                const uint32_t ph = runtime::mem_r32(mem, pp_va + 4);
                if (pw >= 320 && ph >= 240) { w = pw; h = ph; }
            }
            screen_w_ = w;
            screen_h_ = h;
            active_rt_w_ = w;
            active_rt_h_ = h;
            rendering_to_texture_ = false;
            current_vp_ = {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
            if (rhi_) {
                rhi_->init(w, h);
                transient_vb_cap_ = 512u * 1024u;
                transient_ib_cap_ = 128u * 1024u;
                transient_vb_ = rhi_->create_buffer(transient_vb_cap_, true, false);
                transient_ib_ = rhi_->create_buffer(transient_ib_cap_, true, true);
                const float yflip_init[4] = {1.0f, 0.0f, 0.0f, 0.0f};
                rhi_->set_vs_constants(96, yflip_init, 1);
                last_vs_yflip_ = 0;
                sync_ff_ps_constants();
            }
            backbuffer_va_ = alloc_com_object(ComKind::IDirect3DSurface9, 20);
            depthbuffer_va_ = alloc_com_object(ComKind::IDirect3DSurface9, 20);
            active_rt_surf_va_ = backbuffer_va_;
            active_ds_surf_va_ = depthbuffer_va_;
            const uint32_t dev_va = alloc_com_object(ComKind::IDirect3DDevice9, 120);
            if (arena_.in_bounds(out_dev_va, 4)) runtime::mem_w32(mem, out_dev_va, dev_va);
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        default: stdcall_ret(arena_, ctx, d3d9_com_arg_count(static_cast<uint8_t>(ComKind::IDirect3D9), slot), 0); return;
    }
}

void D3D9Hle::handle_device(runtime::GuestCtx& ctx, ComObject& /*obj*/, uint32_t slot) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 1: case 2: stdcall_ret(arena_, ctx, 1, 1); return;
        case 3: stdcall_ret(arena_, ctx, 1, 0); return; // TestCooperativeLevel
        case 4: stdcall_ret(arena_, ctx, 1, 256u * 1024u * 1024u); return; // GetAvailableTextureMem
        case 5: stdcall_ret(arena_, ctx, 1, 0); return; // EvictManagedResources
        case 6: stdcall_ret(arena_, ctx, 2, 0); return; // GetDirect3D
        case 7: fill_device_caps(arg_u32(arena_, ctx, 1)); stdcall_ret(arena_, ctx, 2, 0); return;
        case 8: { // GetDisplayMode
            const uint32_t pmode = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(pmode, 16)) {
                runtime::mem_w32(mem, pmode + 0, screen_w_);
                runtime::mem_w32(mem, pmode + 4, screen_h_);
                runtime::mem_w32(mem, pmode + 8, 60);
                runtime::mem_w32(mem, pmode + 12, 22);
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 9: stdcall_ret(arena_, ctx, 2, 0); return;  // GetCreationParameters
        case 10: stdcall_ret(arena_, ctx, 4, 0); return; // SetCursorProperties
        case 11: stdcall_ret(arena_, ctx, 4, 0); return; // SetCursorPosition
        case 12: stdcall_ret(arena_, ctx, 2, 0); return; // ShowCursor
        case 13: stdcall_ret(arena_, ctx, 3, 0); return; // CreateAdditionalSwapChain
        case 14: stdcall_ret(arena_, ctx, 3, 0); return; // GetSwapChain
        case 15: stdcall_ret(arena_, ctx, 1, 1); return; // GetNumberOfSwapChains
        case 16: stdcall_ret(arena_, ctx, 2, 0); return; // Reset
        case 17: { // Present
            if (rhi_) rhi_->end_frame_and_present();
            ++present_count_;
#ifdef ZWEINX_PROFILE_RECOMP
            const uint32_t frame_draws = draw_call_count_ - prev_present_draws_;
            prev_present_draws_ = draw_call_count_;
            runtime::prof::on_frame_end(present_count_, frame_draws, (present_count_ % 300u) == 0u);
#endif
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 18: { // GetBackBuffer(this, SwapChain, BackBuffer, Type, ppBackBuffer)
            const uint32_t out_va = arg_u32(arena_, ctx, 4);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, backbuffer_va_);
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 19: stdcall_ret(arena_, ctx, 3, 0); return; // GetRasterStatus
        case 20: stdcall_ret(arena_, ctx, 2, 0); return; // SetDialogBoxMode
        case 21: stdcall_ret(arena_, ctx, 4, 0); return; // SetGammaRamp(this, iSwapChain, Flags, pRamp)
        case 22: stdcall_ret(arena_, ctx, 3, 0); return; // GetGammaRamp(this, iSwapChain, pRamp)
        case 23: { // CreateTexture
            const uint32_t w = std::max(arg_u32(arena_, ctx, 1), 1u);
            const uint32_t h = std::max(arg_u32(arena_, ctx, 2), 1u);
            const uint32_t usage = arg_u32(arena_, ctx, 4);
            const uint32_t d3d_fmt = arg_u32(arena_, ctx, 5);
            const uint32_t pool = arg_u32(arena_, ctx, 6);
            const uint32_t out_va = arg_u32(arena_, ctx, 7);
            const uint32_t tex_va = alloc_com_object(ComKind::IDirect3DTexture9, 24);
            if (tex_va == 0) {
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                stdcall_ret(arena_, ctx, 9, 0x8007000Eu);
                return;
            }
            ComObject& tobj = *lookup_obj(tex_va);
            tobj.width = w;
            tobj.height = h;
            tobj.d3d_fmt = d3d_fmt;
            tobj.byte_size = surface_byte_size(w, h, d3d_fmt);
            tobj.is_sysmem = (pool == 2u);
            const bool is_rt = (usage & 1u) != 0;
            if (!tobj.is_sysmem && !is_rt && is_dxt_format(d3d_fmt) && w >= 4u && h >= 4u && (w & 3u) == 0u && (h & 3u) == 0u) {
                if (d3d_fmt == kD3DFmtDXT1) tobj.fmt = rhi::TextureFormat::DXT1;
                else if (d3d_fmt == kD3DFmtDXT3) tobj.fmt = rhi::TextureFormat::DXT3;
                else tobj.fmt = rhi::TextureFormat::DXT5;
            } else {
                tobj.fmt = is_opaque_d3d_format(d3d_fmt) ? rhi::TextureFormat::RGBX8 : rhi::TextureFormat::RGBA8;
            }
            if (rhi_ && !tobj.is_sysmem) {
                tobj.rhi_handle = rhi_->create_texture(w, h, tobj.fmt, is_rt);
                if (tobj.rhi_handle == 0) {
                    release_com_object(tex_va);
                    if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                    stdcall_ret(arena_, ctx, 9, 0x8876017Cu);
                    return;
                }
            }
            ++created_textures_;
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, tex_va);
            stdcall_ret(arena_, ctx, 9, 0);
            return;
        }
        case 26: { // CreateVertexBuffer
            const uint32_t len = std::max(arg_u32(arena_, ctx, 1), 16u);
            const uint32_t pool = arg_u32(arena_, ctx, 4);
            const uint32_t out_va = arg_u32(arena_, ctx, 5);
            const uint32_t staging_va = arena_.guest_heap_alloc(len, 16);
            const uint32_t vb_va = staging_va ? alloc_com_object(ComKind::IDirect3DVertexBuffer9, 16) : 0u;
            if (!staging_va || !vb_va) {
                if (staging_va) arena_.guest_heap_free(staging_va);
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                stdcall_ret(arena_, ctx, 7, 0x8007000Eu);
                return;
            }
            ComObject& bobj = *lookup_obj(vb_va);
            bobj.byte_size = len;
            bobj.is_sysmem = (pool == 2u);
            bobj.staging_va = staging_va;
            if (rhi_ && !bobj.is_sysmem) {
                bobj.rhi_handle = rhi_->create_buffer(len, false, false);
                if (bobj.rhi_handle == 0) {
                    release_com_object(vb_va);
                    if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                    stdcall_ret(arena_, ctx, 7, 0x8876017Cu);
                    return;
                }
            }
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, vb_va);
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 27: { // CreateIndexBuffer
            const uint32_t len = std::max(arg_u32(arena_, ctx, 1), 16u);
            const uint32_t fmt = arg_u32(arena_, ctx, 3);
            const uint32_t pool = arg_u32(arena_, ctx, 4);
            const uint32_t out_va = arg_u32(arena_, ctx, 5);
            const uint32_t staging_va = arena_.guest_heap_alloc(len, 16);
            const uint32_t ib_va = staging_va ? alloc_com_object(ComKind::IDirect3DIndexBuffer9, 16) : 0u;
            if (!staging_va || !ib_va) {
                if (staging_va) arena_.guest_heap_free(staging_va);
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                stdcall_ret(arena_, ctx, 7, 0x8007000Eu);
                return;
            }
            ComObject& bobj = *lookup_obj(ib_va);
            bobj.d3d_fmt = fmt;
            bobj.byte_size = len;
            bobj.is_sysmem = (pool == 2u);
            bobj.staging_va = staging_va;
            if (rhi_ && !bobj.is_sysmem) {
                bobj.rhi_handle = rhi_->create_buffer(len, false, true);
                if (bobj.rhi_handle == 0) {
                    release_com_object(ib_va);
                    if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                    stdcall_ret(arena_, ctx, 7, 0x8876017Cu);
                    return;
                }
            }
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, ib_va);
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 28: case 29: { // CreateRenderTarget / CreateDepthStencilSurface
            const uint32_t w = std::max(arg_u32(arena_, ctx, 1), 1u);
            const uint32_t h = std::max(arg_u32(arena_, ctx, 2), 1u);
            const uint32_t d3d_fmt = arg_u32(arena_, ctx, 3);
            const uint32_t out_va = arg_u32(arena_, ctx, 7);
            const uint32_t s_va = alloc_com_object(ComKind::IDirect3DSurface9, 20);
            if (s_va == 0) {
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                stdcall_ret(arena_, ctx, 9, 0x8007000Eu);
                return;
            }
            ComObject& sobj = *lookup_obj(s_va);
            sobj.width = w;
            sobj.height = h;
            sobj.d3d_fmt = d3d_fmt;
            sobj.byte_size = surface_byte_size(w, h, d3d_fmt);
            if (slot == 28 && rhi_) {
                sobj.fmt = is_opaque_d3d_format(d3d_fmt) ? rhi::TextureFormat::RGBX8 : rhi::TextureFormat::RGBA8;
                sobj.rhi_handle = rhi_->create_texture(w, h, sobj.fmt, true);
                if (sobj.rhi_handle == 0) {
                    release_com_object(s_va);
                    if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                    stdcall_ret(arena_, ctx, 9, 0x8876017Cu);
                    return;
                }
            } else if (slot == 29 && rhi_) {
                sobj.is_depth_surface = true;
                sobj.fmt = rhi::TextureFormat::D24S8;
                sobj.rhi_handle = rhi_->create_texture(w, h, rhi::TextureFormat::D24S8, true);
                if (sobj.rhi_handle == 0) {
                    release_com_object(s_va);
                    if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                    stdcall_ret(arena_, ctx, 9, 0x8876017Cu);
                    return;
                }
            }
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, s_va);
            stdcall_ret(arena_, ctx, 9, 0);
            return;
        }
        case 30: { // UpdateSurface(this, pSrcSurf, pSrcRect, pDstSurf, pDstPt)
            ComObject* s_raw = lookup_obj(arg_u32(arena_, ctx, 1));
            ComObject* d_raw = lookup_obj(arg_u32(arena_, ctx, 3));
            if (s_raw && d_raw) {
                ComObject& s = resolve_surface_target(*s_raw);
                ComObject& d = resolve_surface_target(*d_raw);
                if (s.fmt == rhi::TextureFormat::ASTC_4x4 && s.rhi_handle != 0u) {
                    adopt_astc_texture(s.guest_va, d.guest_va);
                } else if (!s.dxt_cache.empty()) {
                    const bool same_bcn = (s.d3d_fmt == d.d3d_fmt && s.width == d.width && s.height == d.height &&
                                           (d.fmt == rhi::TextureFormat::DXT1 || d.fmt == rhi::TextureFormat::DXT3 || d.fmt == rhi::TextureFormat::DXT5));
                    if (same_bcn) {
                        if (rhi_ && d.rhi_handle) rhi_->update_texture(d.rhi_handle, s.dxt_cache.data(), s.dxt_cache.size());
                    } else {
                        downgrade_bcn_to_rgba8(d);
                        tex_upload_scratch_.resize(static_cast<size_t>(s.width) * s.height * 4u);
                        decode_dxt_surface(s.dxt_cache.data(), s.width, s.height, s.d3d_fmt, tex_upload_scratch_.data());
                        if (rhi_ && d.rhi_handle) rhi_->update_texture(d.rhi_handle, tex_upload_scratch_.data(), tex_upload_scratch_.size());
                        if (d.is_sysmem || d.rhi_handle == 0 || !d.rgba_cache.empty()) d.rgba_cache = tex_upload_scratch_;
                    }
                } else if (!s.rgba_cache.empty()) {
                    downgrade_bcn_to_rgba8(d);
                    if (rhi_ && d.rhi_handle) rhi_->update_texture(d.rhi_handle, s.rgba_cache.data(), s.rgba_cache.size());
                    if (d.is_sysmem || d.rhi_handle == 0 || !d.rgba_cache.empty()) d.rgba_cache = s.rgba_cache;
                }
            }
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 31: { // UpdateTexture(this, pSrcTex, pDstTex)
            ComObject* s = lookup_obj(arg_u32(arena_, ctx, 1));
            ComObject* d = lookup_obj(arg_u32(arena_, ctx, 2));
            if (s && d) {
                if (s->fmt == rhi::TextureFormat::ASTC_4x4 && s->rhi_handle != 0u) {
                    adopt_astc_texture(s->guest_va, d->guest_va);
                } else if (!s->dxt_cache.empty()) {
                    const bool same_bcn = (s->d3d_fmt == d->d3d_fmt && s->width == d->width && s->height == d->height &&
                                           (d->fmt == rhi::TextureFormat::DXT1 || d->fmt == rhi::TextureFormat::DXT3 || d->fmt == rhi::TextureFormat::DXT5));
                    if (same_bcn) {
                        if (rhi_ && d->rhi_handle) rhi_->update_texture(d->rhi_handle, s->dxt_cache.data(), s->dxt_cache.size());
                    } else {
                        downgrade_bcn_to_rgba8(*d);
                        tex_upload_scratch_.resize(static_cast<size_t>(s->width) * s->height * 4u);
                        decode_dxt_surface(s->dxt_cache.data(), s->width, s->height, s->d3d_fmt, tex_upload_scratch_.data());
                        if (rhi_ && d->rhi_handle) rhi_->update_texture(d->rhi_handle, tex_upload_scratch_.data(), tex_upload_scratch_.size());
                        if (d->is_sysmem || d->rhi_handle == 0 || !d->rgba_cache.empty()) d->rgba_cache = tex_upload_scratch_;
                    }
                } else if (!s->rgba_cache.empty()) {
                    downgrade_bcn_to_rgba8(*d);
                    if (rhi_ && d->rhi_handle) rhi_->update_texture(d->rhi_handle, s->rgba_cache.data(), s->rgba_cache.size());
                    if (d->is_sysmem || d->rhi_handle == 0 || !d->rgba_cache.empty()) d->rgba_cache = s->rgba_cache;
                }
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 32: { // GetRenderTargetData(this, pRenderTarget, pDestSurface)
            ComObject* s = lookup_obj(arg_u32(arena_, ctx, 1));
            ComObject* d = lookup_obj(arg_u32(arena_, ctx, 2));
            if (rhi_ && s && d && s->rhi_handle != 0) {
                const uint32_t w = s->width ? s->width : d->width;
                const uint32_t h = s->height ? s->height : d->height;
                if (w > 0 && h > 0) {
                    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4u, 0);
                    if (rhi_->read_texture(s->rhi_handle, rgba.data(), rgba.size())) {
                        auto& dst = *d;
                        if (dst.byte_size == 0) dst.byte_size = surface_byte_size(dst.width, dst.height, dst.d3d_fmt);
                        if (!dst.staging_va) dst.staging_va = arena_.guest_heap_alloc(dst.byte_size, 16);
                        if (dst.staging_va && arena_.in_bounds(dst.staging_va, dst.byte_size)) {
                            uint8_t* out = arena_.ptr(dst.staging_va);
                            const uint32_t dw = std::min(w, dst.width);
                            const uint32_t dh = std::min(h, dst.height);
                            const uint32_t dpitch = surface_pitch(dst.width, dst.d3d_fmt);
                            const uint32_t dbpp = bytes_per_pixel(dst.d3d_fmt);
                            for (uint32_t y = 0; y < dh; ++y) {
                                for (uint32_t x = 0; x < dw; ++x) {
                                    const uint8_t* sp = rgba.data() + (static_cast<size_t>(y) * w + x) * 4u;
                                    uint8_t* dp = out + static_cast<size_t>(y) * dpitch + static_cast<size_t>(x) * dbpp;
                                    const uint8_t r = sp[0], g = sp[1], b = sp[2], a = sp[3];
                                    if (dst.d3d_fmt == 23) { // R5G6B5
                                        const uint16_t p = static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
                                        std::memcpy(dp, &p, 2);
                                    } else if (dst.d3d_fmt == 24 || dst.d3d_fmt == 25) { // X1R5G5B5 / A1R5G5B5
                                        const uint16_t p = static_cast<uint16_t>(((a >= 128 ? 1u : 0u) << 15) | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
                                        std::memcpy(dp, &p, 2);
                                    } else if (dst.d3d_fmt == 26) { // A4R4G4B4
                                        const uint16_t p = static_cast<uint16_t>(((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4));
                                        std::memcpy(dp, &p, 2);
                                    } else if (dst.d3d_fmt == 21 || dst.d3d_fmt == 22) { // A8R8G8B8 / X8R8G8B8
                                        dp[0] = b; dp[1] = g; dp[2] = r; dp[3] = a;
                                    } else if (dbpp == 4) {
                                        dp[0] = r; dp[1] = g; dp[2] = b; dp[3] = a;
                                    }
                                }
                            }
                            dst.has_readback_data = true;
                        }
                    }
                }
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 33: stdcall_ret(arena_, ctx, 3, 0); return; // GetFrontBufferData
        case 34: { // StretchRect(this, pSrcSurf, pSrcRect, pDstSurf, pDstRect, Filter)
            ComObject* s_raw = lookup_obj(arg_u32(arena_, ctx, 1));
            ComObject* d_raw = lookup_obj(arg_u32(arena_, ctx, 3));
            if (s_raw && d_raw) {
                ComObject& s = resolve_surface_target(*s_raw);
                ComObject& d = resolve_surface_target(*d_raw);
                if (!s.dxt_cache.empty()) {
                    const bool same_bcn = (s.d3d_fmt == d.d3d_fmt && s.width == d.width && s.height == d.height &&
                                           (d.fmt == rhi::TextureFormat::DXT1 || d.fmt == rhi::TextureFormat::DXT3 || d.fmt == rhi::TextureFormat::DXT5));
                    if (same_bcn) {
                        if (rhi_ && d.rhi_handle) rhi_->update_texture(d.rhi_handle, s.dxt_cache.data(), s.dxt_cache.size());
                    } else {
                        downgrade_bcn_to_rgba8(d);
                        tex_upload_scratch_.resize(static_cast<size_t>(s.width) * s.height * 4u);
                        decode_dxt_surface(s.dxt_cache.data(), s.width, s.height, s.d3d_fmt, tex_upload_scratch_.data());
                        if (rhi_ && d.rhi_handle) rhi_->update_texture(d.rhi_handle, tex_upload_scratch_.data(), tex_upload_scratch_.size());
                        if (d.is_sysmem || d.rhi_handle == 0 || !d.rgba_cache.empty()) d.rgba_cache = tex_upload_scratch_;
                    }
                } else if (!s.rgba_cache.empty()) {
                    downgrade_bcn_to_rgba8(d);
                    if (rhi_ && d.rhi_handle) rhi_->update_texture(d.rhi_handle, s.rgba_cache.data(), s.rgba_cache.size());
                    if (d.is_sysmem || d.rhi_handle == 0 || !d.rgba_cache.empty()) d.rgba_cache = s.rgba_cache;
                }
            }
            stdcall_ret(arena_, ctx, 6, 0);
            return;
        }
        case 35: stdcall_ret(arena_, ctx, 4, 0); return; // ColorFill
        case 36: { // CreateOffscreenPlainSurface(this, Width, Height, Format, Pool, ppSurface, pShared)
            const uint32_t w = std::max(arg_u32(arena_, ctx, 1), 1u);
            const uint32_t h = std::max(arg_u32(arena_, ctx, 2), 1u);
            const uint32_t d3d_fmt = arg_u32(arena_, ctx, 3);
            const uint32_t out_va = arg_u32(arena_, ctx, 5);
            const uint32_t s_va = alloc_com_object(ComKind::IDirect3DSurface9, 20);
            if (s_va == 0) {
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                stdcall_ret(arena_, ctx, 7, 0x8007000Eu);
                return;
            }
            ComObject& sobj = *lookup_obj(s_va);
            sobj.width = w;
            sobj.height = h;
            sobj.d3d_fmt = d3d_fmt;
            sobj.byte_size = surface_byte_size(w, h, d3d_fmt);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, s_va);
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 37: { // SetRenderTarget(this, RenderTargetIndex, pRenderTarget)
            const uint32_t idx = arg_u32(arena_, ctx, 1);
            const uint32_t surf_va = arg_u32(arena_, ctx, 2);
            if (idx == 0) {
                if (surf_va == 0 || surf_va == backbuffer_va_) {
                    active_rt_surf_va_ = backbuffer_va_;
                    active_rt_w_ = screen_w_;
                    active_rt_h_ = screen_h_;
                    rendering_to_texture_ = false;
                    apply_render_target(true);
                } else {
                    if (ComObject* s = lookup_obj(surf_va); s && s->rhi_handle != 0) {
                        active_rt_surf_va_ = surf_va;
                        active_rt_w_ = s->width ? s->width : screen_w_;
                        active_rt_h_ = s->height ? s->height : screen_h_;
                        rendering_to_texture_ = true;
                        apply_render_target(true);
                    }
                }
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 38: { // GetRenderTarget
            const uint32_t out_va = arg_u32(arena_, ctx, 2);
            const uint32_t rt_va = active_rt_surf_va_ ? active_rt_surf_va_ : backbuffer_va_;
            if (ComObject* o = lookup_obj(rt_va)) ++o->ref_count;
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, rt_va);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 39: { // SetDepthStencilSurface(this, pNewZStencil)
            const uint32_t ds_va = arg_u32(arena_, ctx, 1);
            if (ds_va != active_ds_surf_va_) {
                active_ds_surf_va_ = ds_va;
                apply_render_target(false);
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 40: { // GetDepthStencilSurface
            const uint32_t out_va = arg_u32(arena_, ctx, 1);
            const uint32_t ds_va = active_ds_surf_va_;
            if (ds_va != 0) {
                if (ComObject* o = lookup_obj(ds_va)) ++o->ref_count;
            }
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, ds_va);
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 41: if (rhi_) rhi_->begin_frame(); stdcall_ret(arena_, ctx, 1, 0); return;
        case 42: stdcall_ret(arena_, ctx, 1, 0); return;
        case 43: { // Clear
            const uint32_t flags = arg_u32(arena_, ctx, 3);
            const uint32_t color = arg_u32(arena_, ctx, 4);
            const uint32_t z_bits = arg_u32(arena_, ctx, 5);
            float z = 1.0f;
            std::memcpy(&z, &z_bits, 4);
            const uint32_t stencil = arg_u32(arena_, ctx, 6);
            if (rhi_) rhi_->clear(flags, color, z, static_cast<uint8_t>(stencil));
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 44: { // SetTransform(this, State, pMatrix)
            const uint32_t st = arg_u32(arena_, ctx, 1);
            const uint32_t mat_va = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(mat_va, 64)) {
                int slot_idx = -1;
                if (st == 256u) slot_idx = 0;
                else if (st == 2u) slot_idx = 1;
                else if (st == 3u) slot_idx = 2;
                else if (st >= 16u && st < 24u) slot_idx = static_cast<int>(3u + (st - 16u));
                if (slot_idx >= 0) {
                    std::memcpy(transforms_[static_cast<size_t>(slot_idx)].data(), arena_.ptr(mat_va), 64);
                    if (slot_idx <= 2) wvp_dirty_ = true;
                }
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 45: { // GetTransform
            const uint32_t st = arg_u32(arena_, ctx, 1);
            const uint32_t mat_va = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(mat_va, 64)) {
                int slot_idx = -1;
                if (st == 256u) slot_idx = 0;
                else if (st == 2u) slot_idx = 1;
                else if (st == 3u) slot_idx = 2;
                else if (st >= 16u && st < 24u) slot_idx = static_cast<int>(3u + (st - 16u));
                if (slot_idx >= 0) {
                    std::memcpy(arena_.ptr(mat_va), transforms_[static_cast<size_t>(slot_idx)].data(), 64);
                }
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 46: { // MultiplyTransform(this, State, pMatrix)
            const uint32_t st = arg_u32(arena_, ctx, 1);
            const uint32_t mat_va = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(mat_va, 64)) {
                int slot_idx = -1;
                if (st == 256u) slot_idx = 0;
                else if (st == 2u) slot_idx = 1;
                else if (st == 3u) slot_idx = 2;
                else if (st >= 16u && st < 24u) slot_idx = static_cast<int>(3u + (st - 16u));
                if (slot_idx >= 0) {
                    float m[16], prod[16];
                    std::memcpy(m, arena_.ptr(mat_va), 64);
                    mat4_mul_row(m, transforms_[static_cast<size_t>(slot_idx)].data(), prod);
                    std::memcpy(transforms_[static_cast<size_t>(slot_idx)].data(), prod, 64);
                    if (slot_idx <= 2) wvp_dirty_ = true;
                }
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 47: { // SetViewport
            const uint32_t vp_va = arg_u32(arena_, ctx, 1);
            if (arena_.in_bounds(vp_va, 24)) {
                current_vp_.x = static_cast<float>(runtime::mem_r32(mem, vp_va + 0));
                current_vp_.y = static_cast<float>(runtime::mem_r32(mem, vp_va + 4));
                current_vp_.width = static_cast<float>(runtime::mem_r32(mem, vp_va + 8));
                current_vp_.height = static_cast<float>(runtime::mem_r32(mem, vp_va + 12));
                current_vp_.min_depth = runtime::mem_rf32(mem, vp_va + 16);
                current_vp_.max_depth = runtime::mem_rf32(mem, vp_va + 20);
                if (rhi_) rhi_->set_viewport(current_vp_);
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 48: { // GetViewport
            const uint32_t vp_va = arg_u32(arena_, ctx, 1);
            if (arena_.in_bounds(vp_va, 24)) {
                runtime::mem_w32(mem, vp_va + 0, static_cast<uint32_t>(current_vp_.x));
                runtime::mem_w32(mem, vp_va + 4, static_cast<uint32_t>(current_vp_.y));
                runtime::mem_w32(mem, vp_va + 8, static_cast<uint32_t>(current_vp_.width));
                runtime::mem_w32(mem, vp_va + 12, static_cast<uint32_t>(current_vp_.height));
                runtime::mem_wf32(mem, vp_va + 16, current_vp_.min_depth);
                runtime::mem_wf32(mem, vp_va + 20, current_vp_.max_depth);
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 49: stdcall_ret(arena_, ctx, 2, 0); return; // SetMaterial
        case 51: stdcall_ret(arena_, ctx, 3, 0); return; // SetLight
        case 53: stdcall_ret(arena_, ctx, 3, 0); return; // LightEnable
        case 57: { // SetRenderState
            const uint32_t state = arg_u32(arena_, ctx, 1);
            const uint32_t val = arg_u32(arena_, ctx, 2);
            if (state < render_states_.size()) {
                if (render_states_[state] == val) {
                    stdcall_ret(arena_, ctx, 3, 0);
                    return;
                }
                render_states_[state] = val;
            }
            if (state == 7) depth_.test_enabled = (val != 0);
            else if (state == 14) depth_.write_enabled = (val != 0);
            else if (state == 23) depth_.compare_func = static_cast<uint8_t>(val);
            else if (state == 15) alpha_test_enabled_ = (val != 0);
            else if (state == 22) cull_mode_ = static_cast<uint8_t>(val);
            else if (state == 24) alpha_ref_ = (val & 0xffu);
            else if (state == 25) alpha_func_ = (val >= 1u && val <= 8u) ? val : 8u;
            else if (state == 27) blend_.enabled = (val != 0);
            else if (state == 19) blend_.src_factor = static_cast<uint8_t>(val);
            else if (state == 20) blend_.dst_factor = static_cast<uint8_t>(val);
            else if (state == 171) blend_.op = static_cast<uint8_t>(val);
            if (rhi_) {
                if (state == 7 || state == 14 || state == 23) rhi_->set_depth_state(depth_);
                else if (state == 27 || state == 19 || state == 20 || state == 171) rhi_->set_blend_state(blend_);
                else if (state == 15 || state == 24 || state == 25 || state == 28 || state == 29 || state == 34 || state == 60) {
                    ff_ps_dirty_ = true;
                }
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 58: { // GetRenderState
            const uint32_t state = arg_u32(arena_, ctx, 1);
            const uint32_t dst = arg_u32(arena_, ctx, 2);
            const uint32_t val = (state < render_states_.size()) ? render_states_[state] : 0u;
            if (arena_.in_bounds(dst, 4)) runtime::mem_w32(mem, dst, val);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 64: { // GetTexture(this, Stage, ppTexture)
            const uint32_t stage = arg_u32(arena_, ctx, 1);
            const uint32_t out_va = arg_u32(arena_, ctx, 2);
            const uint32_t v = (stage < bound_tex_va_.size()) ? bound_tex_va_[stage] : 0u;
            if (v != 0) {
                if (ComObject* o = lookup_obj(v)) ++o->ref_count;
            }
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, v);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 65: { // SetTexture
            const uint32_t stage = arg_u32(arena_, ctx, 1);
            const uint32_t tex_va = arg_u32(arena_, ctx, 2);
            if (stage < bound_tex_va_.size() && bound_tex_va_[stage] == tex_va) {
                stdcall_ret(arena_, ctx, 3, 0);
                return;
            }
            const uint32_t prev = (stage < bound_tex_va_.size()) ? bound_tex_va_[stage] : 0u;
            if (stage < bound_tex_va_.size()) bound_tex_va_[stage] = tex_va;
            ComObject* o = (tex_va != 0) ? lookup_obj(tex_va) : nullptr;
            if (rhi_) {
                rhi_->bind_texture(stage, o ? o->rhi_handle : 0);
                if ((stage == 0 || stage == 1) && ((prev == 0u) != (tex_va == 0u))) {
                    ff_ps_dirty_ = true;
                }
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 66: { // GetTextureStageState(this, Stage, Type, pValue)
            const uint32_t stage = arg_u32(arena_, ctx, 1);
            const uint32_t type = arg_u32(arena_, ctx, 2);
            const uint32_t dst = arg_u32(arena_, ctx, 3);
            const uint32_t val = (stage < tss_.size() && type < tss_[stage].size()) ? tss_[stage][type] : 0u;
            if (arena_.in_bounds(dst, 4)) runtime::mem_w32(mem, dst, val);
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 67: { // SetTextureStageState(this, Stage, Type, Value)
            const uint32_t stage = arg_u32(arena_, ctx, 1);
            const uint32_t type = arg_u32(arena_, ctx, 2);
            const uint32_t val = arg_u32(arena_, ctx, 3);
            if (stage < tss_.size() && type < tss_[stage].size()) {
                if (tss_[stage][type] != val) {
                    tss_[stage][type] = val;
                    if ((stage == 0 || stage == 1) && type >= 1u && type <= 6u) {
                        ff_ps_dirty_ = true;
                    }
                }
            }
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 68: { // GetSamplerState(this, Sampler, Type, pValue)
            const uint32_t samp = arg_u32(arena_, ctx, 1);
            const uint32_t type = arg_u32(arena_, ctx, 2);
            const uint32_t dst = arg_u32(arena_, ctx, 3);
            const uint32_t val = (samp < sampler_states_.size() && type < sampler_states_[samp].size())
                                     ? sampler_states_[samp][type] : 0u;
            if (arena_.in_bounds(dst, 4)) runtime::mem_w32(mem, dst, val);
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 69: { // SetSamplerState(this, Sampler, Type, Value)
            const uint32_t samp = arg_u32(arena_, ctx, 1);
            const uint32_t type = arg_u32(arena_, ctx, 2);
            const uint32_t val = arg_u32(arena_, ctx, 3);
            if (samp < sampler_states_.size() && type < sampler_states_[samp].size()) {
                if (sampler_states_[samp][type] != val) {
                    sampler_states_[samp][type] = val;
                    if (rhi_) {
                        if (type == 1u || type == 2u) { // D3DSAMP_ADDRESSU / D3DSAMP_ADDRESSV
                            rhi_->set_sampler_wrap(samp, static_cast<uint8_t>(sampler_states_[samp][1u]),
                                                   static_cast<uint8_t>(sampler_states_[samp][2u]));
                        } else if (type == 5u || type == 6u || type == 7u) { // MAG / MIN / MIPFILTER
                            const uint32_t mag = sampler_states_[samp][5u];
                            const uint32_t minf = sampler_states_[samp][6u];
                            const uint32_t mipf = sampler_states_[samp][7u];
                            const bool point_filter = (mag == 1u || minf == 1u);
                            const bool no_mip = (mipf == 0u);
                            rhi_->set_sampler_filter(samp, point_filter, no_mip);
                        }
                    }
                }
            }
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 70: { // ValidateDevice(this, pNumPasses)
            const uint32_t dst = arg_u32(arena_, ctx, 1);
            if (arena_.in_bounds(dst, 4)) runtime::mem_w32(mem, dst, 1);
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 75: stdcall_ret(arena_, ctx, 2, 0); return; // SetScissorRect
        case 76: stdcall_ret(arena_, ctx, 2, 0); return; // GetScissorRect
        case 77: stdcall_ret(arena_, ctx, 2, 0); return; // SetSoftwareVertexProcessing
        case 78: stdcall_ret(arena_, ctx, 1, 0); return; // GetSoftwareVertexProcessing
        case 79: stdcall_ret(arena_, ctx, 2, 0); return; // SetNPatchMode
        case 80: stdcall_ret(arena_, ctx, 1, 0); return; // GetNPatchMode
        case 81: { // DrawPrimitive(this, Type, StartVertex, PrimCount)
            const uint32_t ptype = arg_u32(arena_, ctx, 1);
            const uint32_t start_v = arg_u32(arena_, ctx, 2);
            const uint32_t prim_count = arg_u32(arena_, ctx, 3);
            const uint32_t vcnt = prim_to_vert_count(ptype, prim_count);
            if (rhi_ && bound_vb_ && prim_count > 0 && vcnt > 0) {
                if (ff_ps_dirty_) sync_ff_ps_constants();
                const bool flip_rtt_y = rendering_to_texture_ && rhi_->needs_rtt_y_flip();
                const int8_t yflip_key = flip_rtt_y ? 1 : 0;
                if (last_vs_yflip_ != yflip_key) {
                    const float yflip[4] = {flip_rtt_y ? -1.0f : 1.0f, 0.0f, 0.0f, 0.0f};
                    rhi_->set_vs_constants(96, yflip, 1);
                    last_vs_yflip_ = yflip_key;
                }
                rhi_->set_cull_mode(cull_mode_, flip_rtt_y);
                rhi_->bind_shaders(rhi_->load_shader_pair(bound_vs_id_, bound_ps_id_));
                rhi::PrimitiveTopology topo = rhi::PrimitiveTopology::TriangleList;
                if (ptype == 5) topo = rhi::PrimitiveTopology::TriangleStrip;
                else if (ptype == 6) topo = rhi::PrimitiveTopology::TriangleFan;
                else if (ptype == 2) topo = rhi::PrimitiveTopology::LineList;
                const rhi::VertexLayout layout = (bound_vs_id_ >= 100u) ? rhi::VertexLayout::Mesh7Vec4 : rhi::VertexLayout::UiSimple;
                if (vcnt <= 65536u) {
                    const rhi::BufferHandle sib = ensure_seq_ib16(vcnt);
                    rhi_->draw_indexed(topo, bound_vb_, bound_vb_stride_, sib, vcnt, 0, static_cast<int32_t>(start_v), layout, false);
                } else {
                    up_idxs32_.resize(vcnt);
                    for (uint32_t i = 0; i < vcnt; ++i) up_idxs32_[i] = i;
                    ensure_transient_buffers(0, up_idxs32_.size() * sizeof(uint32_t));
                    rhi_->update_buffer(transient_ib_, 0, up_idxs32_.data(), up_idxs32_.size() * sizeof(uint32_t));
                    rhi_->draw_indexed(topo, bound_vb_, bound_vb_stride_, transient_ib_, vcnt, 0, static_cast<int32_t>(start_v), layout, true);
                }
            }
            ++draw_call_count_;
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 82: { // DrawIndexedPrimitive(this, Type, BaseVertexIndex, MinIndex, NumVertices, StartIndex, PrimCount)
            const uint32_t ptype = arg_u32(arena_, ctx, 1);
            const int32_t base_vertex = static_cast<int32_t>(arg_u32(arena_, ctx, 2));
            const uint32_t start_index = arg_u32(arena_, ctx, 5);
            const uint32_t prim_count = arg_u32(arena_, ctx, 6);
            if (rhi_ && bound_vb_ && bound_ib_ && prim_count > 0) {
                if (ff_ps_dirty_) sync_ff_ps_constants();
                const bool flip_rtt_y = rendering_to_texture_ && rhi_->needs_rtt_y_flip();
                const int8_t yflip_key = flip_rtt_y ? 1 : 0;
                if (last_vs_yflip_ != yflip_key) {
                    const float yflip[4] = {flip_rtt_y ? -1.0f : 1.0f, 0.0f, 0.0f, 0.0f};
                    rhi_->set_vs_constants(96, yflip, 1);
                    last_vs_yflip_ = yflip_key;
                }
                rhi_->set_cull_mode(cull_mode_, flip_rtt_y);
                rhi_->bind_shaders(rhi_->load_shader_pair(bound_vs_id_, bound_ps_id_));
                rhi::PrimitiveTopology topo = rhi::PrimitiveTopology::TriangleList;
                if (ptype == 5) topo = rhi::PrimitiveTopology::TriangleStrip;
                else if (ptype == 6) topo = rhi::PrimitiveTopology::TriangleFan;
                else if (ptype == 2) topo = rhi::PrimitiveTopology::LineList;
                const uint32_t icnt = prim_to_vert_count(ptype, prim_count);
                const rhi::VertexLayout layout = (bound_vs_id_ >= 100u) ? rhi::VertexLayout::Mesh7Vec4 : rhi::VertexLayout::UiSimple;
                rhi_->draw_indexed(topo, bound_vb_, bound_vb_stride_, bound_ib_, icnt, start_index, base_vertex, layout, bound_ib_32bit_);
            }
            ++draw_call_count_;
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 83: { // DrawPrimitiveUP(this, PrimType, PrimCount, pVerts, Stride)
            const uint32_t ptype = arg_u32(arena_, ctx, 1);
            const uint32_t pcnt = arg_u32(arena_, ctx, 2);
            const uint32_t vdata = arg_u32(arena_, ctx, 3);
            const uint32_t stride = arg_u32(arena_, ctx, 4);
            const uint32_t vcnt = prim_to_vert_count(ptype, pcnt);
            if (rhi_ && stride >= 12 && pcnt > 0 && vcnt >= 2 && vcnt <= 16384 &&
                arena_.in_bounds(vdata, static_cast<size_t>(vcnt) * stride)) {
                const bool flip_rtt_y = rendering_to_texture_ && rhi_->needs_rtt_y_flip();
                const bool is_rhw = (bound_fvf_ & 0x04u) != 0;
                const bool has_normal = (bound_fvf_ & 0x10u) != 0;
                const bool has_diffuse = (bound_fvf_ & 0x40u) != 0;
                const bool has_specular = (bound_fvf_ & 0x80u) != 0;
                const uint32_t tex_count = (bound_fvf_ & 0x0f00u) >> 8;

                uint32_t off = is_rhw ? 16u : 12u;
                if (has_normal) off += 12u;
                const uint32_t diffuse_off = off;
                if (has_diffuse) off += 4u;
                const uint32_t specular_off = off;
                if (has_specular) off += 4u;
                const uint32_t uv_off = off;
                const bool spec_enabled = (render_states_[29] != 0u);

                rhi::PrimitiveTopology draw_topo = rhi::PrimitiveTopology::TriangleList;
                if (ptype == 2) draw_topo = rhi::PrimitiveTopology::LineList;
                else if (ptype == 5) draw_topo = rhi::PrimitiveTopology::TriangleStrip;
                else if (ptype == 6) draw_topo = rhi::PrimitiveTopology::TriangleFan;
                const rhi::BufferHandle sib = ensure_seq_ib16(vcnt);

                if (bound_ps_id_ >= 100u) {
                    if (ff_ps_dirty_) sync_ff_ps_constants();
                    auto& verts = up_quad_verts_;
                    verts.resize(vcnt);
                    for (uint32_t i = 0; i < vcnt; ++i) {
                        const uint32_t base = vdata + i * stride;
                        float x = runtime::mem_rf32(mem, base + 0);
                        float y = runtime::mem_rf32(mem, base + 4);
                        float z = runtime::mem_rf32(mem, base + 8);
                        transform_ff_pos(x, y, z, is_rhw, flip_rtt_y);
                        float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
                        if (has_diffuse && diffuse_off + 4u <= stride) {
                            const uint32_t c = runtime::mem_r32(mem, base + diffuse_off);
                            a = static_cast<float>((c >> 24) & 0xffu) / 255.0f;
                            r = static_cast<float>((c >> 16) & 0xffu) / 255.0f;
                            g = static_cast<float>((c >> 8) & 0xffu) / 255.0f;
                            b = static_cast<float>(c & 0xffu) / 255.0f;
                        }
                        float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;
                        if (has_specular && spec_enabled && specular_off + 4u <= stride) {
                            const uint32_t sc = runtime::mem_r32(mem, base + specular_off);
                            sa = static_cast<float>((sc >> 24) & 0xffu) / 255.0f;
                            sr = static_cast<float>((sc >> 16) & 0xffu) / 255.0f;
                            sg = static_cast<float>((sc >> 8) & 0xffu) / 255.0f;
                            sb = static_cast<float>(sc & 0xffu) / 255.0f;
                        }
                        float uvs[8]{};
                        for (uint32_t k = 0; k < 4u; ++k) {
                            const uint32_t uoff = uv_off + (k < tex_count ? k : 0u) * 8u;
                            if (tex_count > 0 && uoff + 8u <= stride) {
                                uvs[k * 2 + 0] = runtime::mem_rf32(mem, base + uoff);
                                uvs[k * 2 + 1] = runtime::mem_rf32(mem, base + uoff + 4u);
                            }
                        }
                        verts[i] = {x, y, z, r, g, b, a, uvs[0], uvs[1], uvs[2], uvs[3], uvs[4], uvs[5], uvs[6], uvs[7], sr, sg, sb, sa};
                    }
                    ensure_transient_buffers(verts.size() * sizeof(Quad4UvVert), 0);
                    rhi_->set_cull_mode(1, false);
                    rhi_->bind_shaders(rhi_->load_shader_pair(0, bound_ps_id_));
                    rhi_->update_buffer(transient_vb_, 0, verts.data(), verts.size() * sizeof(Quad4UvVert));
                    rhi_->draw_indexed(draw_topo, transient_vb_, sizeof(Quad4UvVert),
                                       sib, vcnt, 0, 0, rhi::VertexLayout::Quad4Uv, false);
                } else {
                    if (ff_ps_dirty_) sync_ff_ps_constants();
                    auto& verts = up_simple_verts_;
                    verts.resize(vcnt);
                    for (uint32_t i = 0; i < vcnt; ++i) {
                        const uint32_t base = vdata + i * stride;
                        float x = runtime::mem_rf32(mem, base + 0);
                        float y = runtime::mem_rf32(mem, base + 4);
                        float z = runtime::mem_rf32(mem, base + 8);
                        transform_ff_pos(x, y, z, is_rhw, flip_rtt_y);
                        float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
                        if (has_diffuse && diffuse_off + 4u <= stride) {
                            const uint32_t c = runtime::mem_r32(mem, base + diffuse_off);
                            a = static_cast<float>((c >> 24) & 0xffu) / 255.0f;
                            r = static_cast<float>((c >> 16) & 0xffu) / 255.0f;
                            g = static_cast<float>((c >> 8) & 0xffu) / 255.0f;
                            b = static_cast<float>(c & 0xffu) / 255.0f;
                        }
                        float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;
                        if (has_specular && spec_enabled && specular_off + 4u <= stride) {
                            const uint32_t sc = runtime::mem_r32(mem, base + specular_off);
                            sa = static_cast<float>((sc >> 24) & 0xffu) / 255.0f;
                            sr = static_cast<float>((sc >> 16) & 0xffu) / 255.0f;
                            sg = static_cast<float>((sc >> 8) & 0xffu) / 255.0f;
                            sb = static_cast<float>(sc & 0xffu) / 255.0f;
                        }
                        float u = 0.0f, v = 0.0f;
                        if (tex_count > 0 && uv_off + 8u <= stride) {
                            u = runtime::mem_rf32(mem, base + uv_off);
                            v = runtime::mem_rf32(mem, base + uv_off + 4u);
                        }
                        verts[i] = {x, y, z, u, v, r, g, b, a, sr, sg, sb, sa};
                    }
                    ensure_transient_buffers(verts.size() * sizeof(SimpleVert), 0);
                    rhi_->set_cull_mode(1, false);
                    rhi_->bind_shaders(rhi_->load_shader_pair(0, 0));
                    rhi_->update_buffer(transient_vb_, 0, verts.data(), verts.size() * sizeof(SimpleVert));
                    rhi_->draw_indexed(draw_topo, transient_vb_, sizeof(SimpleVert),
                                       sib, vcnt, 0, 0, rhi::VertexLayout::UiSimple, false);
                }
            }
            ++draw_call_count_;
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 84: { // DrawIndexedPrimitiveUP(this, PrimType, MinVertexIndex, NumVertices, PrimCount, pIndexData, IndexFormat, pVertData, Stride)
            const uint32_t ptype = arg_u32(arena_, ctx, 1);
            const uint32_t min_v = arg_u32(arena_, ctx, 2);
            const uint32_t num_v = arg_u32(arena_, ctx, 3);
            const uint32_t pcnt = arg_u32(arena_, ctx, 4);
            const uint32_t idata = arg_u32(arena_, ctx, 5);
            const uint32_t ifmt = arg_u32(arena_, ctx, 6);
            const uint32_t vdata = arg_u32(arena_, ctx, 7);
            const uint32_t stride = arg_u32(arena_, ctx, 8);
            const uint32_t total_v = min_v + num_v;
            const uint32_t icnt = prim_to_vert_count(ptype, pcnt);
            const uint32_t idx_bytes = (ifmt == 102u) ? 4u : 2u;
            if (rhi_ && pcnt > 0 && num_v > 0 && stride >= 12 && icnt > 0 &&
                arena_.in_bounds(vdata, static_cast<size_t>(total_v) * stride) &&
                arena_.in_bounds(idata, static_cast<size_t>(icnt) * idx_bytes)) {
                const bool idx32 = (idx_bytes == 4u);
                const void* idx_src = arena_.ptr(idata);
                const size_t ib_bytes = static_cast<size_t>(icnt) * idx_bytes;
                rhi::PrimitiveTopology topo = rhi::PrimitiveTopology::TriangleList;
                if (ptype == 5) topo = rhi::PrimitiveTopology::TriangleStrip;
                else if (ptype == 6) topo = rhi::PrimitiveTopology::TriangleFan;
                else if (ptype == 2) topo = rhi::PrimitiveTopology::LineList;

                const bool flip_rtt_y = rendering_to_texture_ && rhi_->needs_rtt_y_flip();
                if (ff_ps_dirty_) sync_ff_ps_constants();
                const int32_t base_vtx = -static_cast<int32_t>(min_v);
                if (bound_vs_id_ >= 100u) {
                    const int8_t yflip_key = flip_rtt_y ? 1 : 0;
                    if (last_vs_yflip_ != yflip_key) {
                        const float yflip[4] = {flip_rtt_y ? -1.0f : 1.0f, 0.0f, 0.0f, 0.0f};
                        rhi_->set_vs_constants(96, yflip, 1);
                        last_vs_yflip_ = yflip_key;
                    }
                    const size_t vb_bytes = static_cast<size_t>(num_v) * stride;
                    ensure_transient_buffers(vb_bytes, ib_bytes);
                    rhi_->set_cull_mode(cull_mode_, flip_rtt_y);
                    rhi_->bind_shaders(rhi_->load_shader_pair(bound_vs_id_, bound_ps_id_));
                    rhi_->update_buffer(transient_vb_, 0, arena_.ptr(vdata + min_v * stride), vb_bytes);
                    rhi_->update_buffer(transient_ib_, 0, idx_src, ib_bytes);
                    rhi_->draw_indexed(topo, transient_vb_, stride, transient_ib_, icnt, 0, base_vtx, rhi::VertexLayout::Mesh7Vec4, idx32);
                } else {
                    const bool is_rhw = (bound_fvf_ & 0x04u) != 0;
                    const bool has_normal = (bound_fvf_ & 0x10u) != 0;
                    const bool has_diffuse = (bound_fvf_ & 0x40u) != 0;
                    const bool has_specular = (bound_fvf_ & 0x80u) != 0;
                    const uint32_t tex_count = (bound_fvf_ & 0x0f00u) >> 8;
                    uint32_t off = is_rhw ? 16u : 12u;
                    if (has_normal) off += 12u;
                    const uint32_t diffuse_off = off;
                    if (has_diffuse) off += 4u;
                    const uint32_t specular_off = off;
                    if (has_specular) off += 4u;
                    const uint32_t uv_off = off;
                    const bool spec_enabled = (render_states_[29] != 0u);

                    if (bound_ps_id_ >= 100u) {
                        auto& verts = up_quad_verts_;
                        verts.resize(num_v);
                        for (uint32_t i = 0; i < num_v; ++i) {
                            const uint32_t base = vdata + (min_v + i) * stride;
                            float x = runtime::mem_rf32(mem, base + 0);
                            float y = runtime::mem_rf32(mem, base + 4);
                            float z = runtime::mem_rf32(mem, base + 8);
                            transform_ff_pos(x, y, z, is_rhw, flip_rtt_y);
                            float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
                            if (has_diffuse && diffuse_off + 4u <= stride) {
                                const uint32_t c = runtime::mem_r32(mem, base + diffuse_off);
                                a = static_cast<float>((c >> 24) & 0xffu) / 255.0f;
                                r = static_cast<float>((c >> 16) & 0xffu) / 255.0f;
                                g = static_cast<float>((c >> 8) & 0xffu) / 255.0f;
                                b = static_cast<float>(c & 0xffu) / 255.0f;
                            }
                            float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;
                            if (has_specular && spec_enabled && specular_off + 4u <= stride) {
                                const uint32_t sc = runtime::mem_r32(mem, base + specular_off);
                                sa = static_cast<float>((sc >> 24) & 0xffu) / 255.0f;
                                sr = static_cast<float>((sc >> 16) & 0xffu) / 255.0f;
                                sg = static_cast<float>((sc >> 8) & 0xffu) / 255.0f;
                                sb = static_cast<float>(sc & 0xffu) / 255.0f;
                            }
                            float uvs[8]{};
                            for (uint32_t k = 0; k < 4u; ++k) {
                                const uint32_t uoff = uv_off + (k < tex_count ? k : 0u) * 8u;
                                if (tex_count > 0 && uoff + 8u <= stride) {
                                    uvs[k * 2 + 0] = runtime::mem_rf32(mem, base + uoff);
                                    uvs[k * 2 + 1] = runtime::mem_rf32(mem, base + uoff + 4u);
                                }
                            }
                            verts[i] = {x, y, z, r, g, b, a, uvs[0], uvs[1], uvs[2], uvs[3], uvs[4], uvs[5], uvs[6], uvs[7], sr, sg, sb, sa};
                        }
                        ensure_transient_buffers(verts.size() * sizeof(Quad4UvVert), ib_bytes);
                        rhi_->set_cull_mode(1, false);
                        rhi_->bind_shaders(rhi_->load_shader_pair(0, bound_ps_id_));
                        rhi_->update_buffer(transient_vb_, 0, verts.data(), verts.size() * sizeof(Quad4UvVert));
                        rhi_->update_buffer(transient_ib_, 0, idx_src, ib_bytes);
                        rhi_->draw_indexed(topo, transient_vb_, sizeof(Quad4UvVert), transient_ib_, icnt, 0, base_vtx, rhi::VertexLayout::Quad4Uv, idx32);
                    } else {
                        auto& verts = up_simple_verts_;
                        verts.resize(num_v);
                        for (uint32_t i = 0; i < num_v; ++i) {
                            const uint32_t base = vdata + (min_v + i) * stride;
                            float x = runtime::mem_rf32(mem, base + 0);
                            float y = runtime::mem_rf32(mem, base + 4);
                            float z = runtime::mem_rf32(mem, base + 8);
                            transform_ff_pos(x, y, z, is_rhw, flip_rtt_y);
                            float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
                            if (has_diffuse && diffuse_off + 4u <= stride) {
                                const uint32_t c = runtime::mem_r32(mem, base + diffuse_off);
                                a = static_cast<float>((c >> 24) & 0xffu) / 255.0f;
                                r = static_cast<float>((c >> 16) & 0xffu) / 255.0f;
                                g = static_cast<float>((c >> 8) & 0xffu) / 255.0f;
                                b = static_cast<float>(c & 0xffu) / 255.0f;
                            }
                            float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;
                            if (has_specular && spec_enabled && specular_off + 4u <= stride) {
                                const uint32_t sc = runtime::mem_r32(mem, base + specular_off);
                                sa = static_cast<float>((sc >> 24) & 0xffu) / 255.0f;
                                sr = static_cast<float>((sc >> 16) & 0xffu) / 255.0f;
                                sg = static_cast<float>((sc >> 8) & 0xffu) / 255.0f;
                                sb = static_cast<float>(sc & 0xffu) / 255.0f;
                            }
                            float u = 0.0f, v = 0.0f;
                            if (tex_count > 0 && uv_off + 8u <= stride) {
                                u = runtime::mem_rf32(mem, base + uv_off);
                                v = runtime::mem_rf32(mem, base + uv_off + 4u);
                            }
                            verts[i] = {x, y, z, u, v, r, g, b, a, sr, sg, sb, sa};
                        }
                        ensure_transient_buffers(verts.size() * sizeof(SimpleVert), ib_bytes);
                        rhi_->set_cull_mode(is_rhw ? 1 : cull_mode_, flip_rtt_y);
                        rhi_->bind_shaders(rhi_->load_shader_pair(0, 0));
                        rhi_->update_buffer(transient_vb_, 0, verts.data(), verts.size() * sizeof(SimpleVert));
                        rhi_->update_buffer(transient_ib_, 0, idx_src, ib_bytes);
                        rhi_->draw_indexed(topo, transient_vb_, sizeof(SimpleVert), transient_ib_, icnt, 0, base_vtx, rhi::VertexLayout::UiSimple, idx32);
                    }
                }
            }
            ++draw_call_count_;
            stdcall_ret(arena_, ctx, 9, 0);
            return;
        }
        case 86: { // CreateVertexDeclaration
            const uint32_t out_va = arg_u32(arena_, ctx, 2);
            const uint32_t d_va = alloc_com_object(ComKind::IDirect3DVertexDeclaration9, 8);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, d_va);
            stdcall_ret(arena_, ctx, 3, d_va ? 0u : 0x8007000Eu);
            return;
        }
        case 87: stdcall_ret(arena_, ctx, 2, 0); return; // SetVertexDeclaration
        case 89: bound_fvf_ = arg_u32(arena_, ctx, 1); stdcall_ret(arena_, ctx, 2, 0); return; // SetFVF
        case 91: { // CreateVertexShader(this, pFunction, ppShader)
            const uint32_t fn_va = arg_u32(arena_, ctx, 1);
            const uint32_t out_va = arg_u32(arena_, ctx, 2);
            const uint32_t sh_va = alloc_com_object(ComKind::IDirect3DVertexShader9, 8);
            if (sh_va == 0) {
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                stdcall_ret(arena_, ctx, 3, 0x8007000Eu);
                return;
            }
            if (arena_.in_bounds(fn_va, 4)) lookup_obj(sh_va)->shader_id = runtime::mem_r32(mem, fn_va);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, sh_va);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 92: { // SetVertexShader
            bound_vs_ = arg_u32(arena_, ctx, 1);
            ComObject* o = (bound_vs_ != 0) ? lookup_obj(bound_vs_) : nullptr;
            const uint32_t new_id = o ? o->shader_id : 0u;
            if (new_id != bound_vs_id_) {
                bound_vs_id_ = new_id;
                ff_ps_dirty_ = true;
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 94: { // SetVertexShaderConstantF
            const uint32_t start = arg_u32(arena_, ctx, 1);
            const uint32_t data_va = arg_u32(arena_, ctx, 2);
            const uint32_t count = arg_u32(arena_, ctx, 3);
            if (rhi_ && start < 96u && count > 0u) {
                const uint32_t clamped = std::min(count, 96u - start);
                if (arena_.in_bounds(data_va, static_cast<size_t>(clamped) * 16u)) {
                    rhi_->set_vs_constants(start, reinterpret_cast<const float*>(arena_.ptr(data_va)), clamped);
                }
            }
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 100: { // SetStreamSource
            const uint32_t vb_va = arg_u32(arena_, ctx, 2);
            const uint32_t stride = arg_u32(arena_, ctx, 4);
            ComObject* o = lookup_obj(vb_va);
            if (o && o->is_sysmem && o->rhi_handle == 0 && rhi_ && o->byte_size > 0 &&
                arena_.in_bounds(o->staging_va, o->byte_size)) {
                o->is_sysmem = false;
                o->rhi_handle = rhi_->create_buffer(o->byte_size, false, false);
                rhi_->update_buffer(o->rhi_handle, 0, arena_.ptr(o->staging_va), o->byte_size);
            }
            bound_vb_ = o ? o->rhi_handle : 0;
            bound_vb_stride_ = stride;
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 104: { // SetIndices
            const uint32_t ib_va = arg_u32(arena_, ctx, 1);
            ComObject* o = lookup_obj(ib_va);
            if (o && o->is_sysmem && o->rhi_handle == 0 && rhi_ && o->byte_size > 0 &&
                arena_.in_bounds(o->staging_va, o->byte_size)) {
                o->is_sysmem = false;
                o->rhi_handle = rhi_->create_buffer(o->byte_size, false, true);
                rhi_->update_buffer(o->rhi_handle, 0, arena_.ptr(o->staging_va), o->byte_size);
            }
            bound_ib_ = o ? o->rhi_handle : 0;
            bound_ib_32bit_ = (o && o->d3d_fmt == 102u);
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 106: { // CreatePixelShader(this, pFunction, ppShader)
            const uint32_t fn_va = arg_u32(arena_, ctx, 1);
            const uint32_t out_va = arg_u32(arena_, ctx, 2);
            const uint32_t sh_va = alloc_com_object(ComKind::IDirect3DPixelShader9, 8);
            if (sh_va == 0) {
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                stdcall_ret(arena_, ctx, 3, 0x8007000Eu);
                return;
            }
            if (arena_.in_bounds(fn_va, 4)) lookup_obj(sh_va)->shader_id = runtime::mem_r32(mem, fn_va);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, sh_va);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 107: { // SetPixelShader
            bound_ps_ = arg_u32(arena_, ctx, 1);
            ComObject* o = (bound_ps_ != 0) ? lookup_obj(bound_ps_) : nullptr;
            bound_ps_id_ = o ? o->shader_id : 0u;
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 109: { // SetPixelShaderConstantF
            const uint32_t start = arg_u32(arena_, ctx, 1);
            const uint32_t data_va = arg_u32(arena_, ctx, 2);
            const uint32_t count = arg_u32(arena_, ctx, 3);
            if (rhi_ && start < 16u && count > 0 && arena_.in_bounds(data_va, static_cast<size_t>(count) * 16u)) {
                const uint32_t clamped = std::min(count, 16u - start);
                rhi_->set_ps_constants(start, reinterpret_cast<const float*>(arena_.ptr(data_va)), clamped);
            }
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        default:
            unhandled_device_slots_.insert(slot);
            stdcall_ret(arena_, ctx, d3d9_com_arg_count(static_cast<uint8_t>(ComKind::IDirect3DDevice9), slot), 0);
            return;
    }
}

void D3D9Hle::handle_texture(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 0: stdcall_ret(arena_, ctx, 3, 0); return; // QueryInterface
        case 1: stdcall_ret(arena_, ctx, 1, ++obj.ref_count); return; // AddRef
        case 2: stdcall_ret(arena_, ctx, 1, release_com_object(obj.guest_va)); return; // Release
        case 3: stdcall_ret(arena_, ctx, 2, 0); return; // GetDevice
        case 4: stdcall_ret(arena_, ctx, 5, 0); return; // SetPrivateData
        case 5: stdcall_ret(arena_, ctx, 4, 0); return; // GetPrivateData
        case 6: stdcall_ret(arena_, ctx, 2, 0); return; // FreePrivateData
        case 7: stdcall_ret(arena_, ctx, 2, 0); return; // SetPriority
        case 8: stdcall_ret(arena_, ctx, 1, 0); return; // GetPriority
        case 9: stdcall_ret(arena_, ctx, 1, 0); return; // PreLoad
        case 10: stdcall_ret(arena_, ctx, 1, 3); return; // GetType -> D3DRTYPE_TEXTURE
        case 11: stdcall_ret(arena_, ctx, 2, 0); return; // SetLOD
        case 12: stdcall_ret(arena_, ctx, 1, 0); return; // GetLOD
        case 13: stdcall_ret(arena_, ctx, 1, 1); return; // GetLevelCount -> 1
        case 14: stdcall_ret(arena_, ctx, 2, 0); return; // SetAutoGenFilterType
        case 15: stdcall_ret(arena_, ctx, 1, 2); return; // GetAutoGenFilterType
        case 16: stdcall_ret(arena_, ctx, 1, 0); return; // GenerateMipSubLevels
        case 17: { // GetLevelDesc(this, Level, pDesc)
            const uint32_t desc_va = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(desc_va, 32)) {
                runtime::mem_w32(mem, desc_va + 0, obj.d3d_fmt);
                runtime::mem_w32(mem, desc_va + 4, 3); // D3DRTYPE_TEXTURE
                runtime::mem_w32(mem, desc_va + 24, obj.width);
                runtime::mem_w32(mem, desc_va + 28, obj.height);
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 18: { // GetSurfaceLevel(this, Level, ppSurfaceLevel)
            const uint32_t out_va = arg_u32(arena_, ctx, 2);
            const uint32_t parent_va = obj.guest_va;
            const uint32_t w = obj.width, h = obj.height, fmt = obj.d3d_fmt, bsz = obj.byte_size, rh = obj.rhi_handle;
            const uint32_t s_va = alloc_com_object(ComKind::IDirect3DSurface9, 20);
            if (s_va == 0) {
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                stdcall_ret(arena_, ctx, 3, 0x8007000Eu);
                return;
            }
            if (ComObject* p = lookup_obj(parent_va)) ++p->ref_count;
            ComObject& sobj = *lookup_obj(s_va);
            sobj.parent_tex_va = parent_va;
            sobj.width = w;
            sobj.height = h;
            sobj.d3d_fmt = fmt;
            sobj.byte_size = bsz;
            sobj.rhi_handle = rh;
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, s_va);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 19: { // LockRect(this, Level, pLockedRect, pRect, Flags)
            const bool ok = lock_rect_common(obj, arg_u32(arena_, ctx, 2), arg_u32(arena_, ctx, 3));
            stdcall_ret(arena_, ctx, 5, ok ? 0u : 0x8007000Eu);
            return;
        }
        case 20: { // UnlockRect(this, Level)
            upload_texture_converted(obj);
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 21: stdcall_ret(arena_, ctx, 2, 0); return; // AddDirtyRect(this, pDirtyRect)
        default: stdcall_ret(arena_, ctx, d3d9_com_arg_count(static_cast<uint8_t>(ComKind::IDirect3DTexture9), slot), 0); return;
    }
}

void D3D9Hle::handle_surface(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 0: stdcall_ret(arena_, ctx, 3, 0x80004002u); return; // QueryInterface
        case 1: stdcall_ret(arena_, ctx, 1, ++obj.ref_count); return;
        case 2: stdcall_ret(arena_, ctx, 1, release_com_object(obj.guest_va)); return;
        case 3: case 6: case 7: case 15: case 16: stdcall_ret(arena_, ctx, 2, 0); return; // GetDevice/FreePrivateData/SetPriority/GetDC/ReleaseDC
        case 4: stdcall_ret(arena_, ctx, 5, 0); return; // SetPrivateData
        case 5: stdcall_ret(arena_, ctx, 4, 0); return; // GetPrivateData
        case 8: case 9: case 10: stdcall_ret(arena_, ctx, 1, 0); return; // GetPriority/PreLoad/GetType
        case 11: stdcall_ret(arena_, ctx, 3, 0); return; // GetContainer
        case 12: { // GetDesc
            const uint32_t desc_va = arg_u32(arena_, ctx, 1);
            if (arena_.in_bounds(desc_va, 32)) {
                runtime::mem_w32(mem, desc_va + 0, obj.d3d_fmt);
                runtime::mem_w32(mem, desc_va + 24, obj.width ? obj.width : screen_w_);
                runtime::mem_w32(mem, desc_va + 28, obj.height ? obj.height : screen_h_);
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 13: { // LockRect(this, pLockedRect, pRect, Flags)
            const bool ok = lock_rect_common(obj, arg_u32(arena_, ctx, 1), arg_u32(arena_, ctx, 2));
            stdcall_ret(arena_, ctx, 4, ok ? 0u : 0x8007000Eu);
            return;
        }
        case 14: // UnlockRect(this)
            upload_texture_converted(obj);
            stdcall_ret(arena_, ctx, 1, 0);
            return;
        default: stdcall_ret(arena_, ctx, d3d9_com_arg_count(static_cast<uint8_t>(ComKind::IDirect3DSurface9), slot), 0); return;
    }
}

void D3D9Hle::handle_buffer(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot, bool /*is_index*/) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 0: stdcall_ret(arena_, ctx, 3, 0x80004002u); return; // QueryInterface
        case 1: stdcall_ret(arena_, ctx, 1, ++obj.ref_count); return;
        case 2: stdcall_ret(arena_, ctx, 1, release_com_object(obj.guest_va)); return;
        case 3: case 6: case 7: case 13: stdcall_ret(arena_, ctx, 2, 0); return; // GetDevice/FreePrivateData/SetPriority/GetDesc
        case 4: stdcall_ret(arena_, ctx, 5, 0); return; // SetPrivateData
        case 5: stdcall_ret(arena_, ctx, 4, 0); return; // GetPrivateData
        case 8: case 9: case 10: stdcall_ret(arena_, ctx, 1, 0); return; // GetPriority/PreLoad/GetType
        case 11: { // Lock(this, OffsetToLock, SizeToLock, ppbData, Flags)
            const uint32_t offset = std::min(arg_u32(arena_, ctx, 1), obj.byte_size);
            const uint32_t sz_req = arg_u32(arena_, ctx, 2);
            const uint32_t ppb_va = arg_u32(arena_, ctx, 3);
            const uint32_t lock_flags = arg_u32(arena_, ctx, 4);
            obj.lock_buf_off = offset;
            obj.lock_buf_size = (sz_req == 0 || offset + sz_req > obj.byte_size)
                                    ? (obj.byte_size - offset) : sz_req;
            obj.lock_buf_readonly = (lock_flags & 0x10u) != 0u; // D3DLOCK_READONLY
            if (arena_.in_bounds(ppb_va, 4)) runtime::mem_w32(mem, ppb_va, obj.staging_va + offset);
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 12: { // Unlock
            const uint32_t off = std::min(obj.lock_buf_off, obj.byte_size);
            const uint32_t sz = (obj.lock_buf_size > 0 && off + obj.lock_buf_size <= obj.byte_size)
                                    ? obj.lock_buf_size : (obj.byte_size - off);
            if (!obj.lock_buf_readonly && rhi_ && obj.rhi_handle && sz > 0 &&
                arena_.in_bounds(obj.staging_va + off, sz)) {
                rhi_->update_buffer(obj.rhi_handle, off, arena_.ptr(obj.staging_va + off), sz);
            }
            obj.lock_buf_off = 0;
            obj.lock_buf_size = 0;
            obj.lock_buf_readonly = false;
            stdcall_ret(arena_, ctx, 1, 0);
            return;
        }
        default: stdcall_ret(arena_, ctx, d3d9_com_arg_count(static_cast<uint8_t>(ComKind::IDirect3DVertexBuffer9), slot), 0); return;
    }
}

void D3D9Hle::handle_d3dx_buffer(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot) {
    switch (slot) {
        case 0: stdcall_ret(arena_, ctx, 3, 0x80004002u); return; // QueryInterface
        case 1: stdcall_ret(arena_, ctx, 1, ++obj.ref_count); return;
        case 2: stdcall_ret(arena_, ctx, 1, release_com_object(obj.guest_va)); return;
        case 3: stdcall_ret(arena_, ctx, 1, obj.staging_va); return;
        case 4: stdcall_ret(arena_, ctx, 1, obj.byte_size); return;
        default: stdcall_ret(arena_, ctx, d3d9_com_arg_count(static_cast<uint8_t>(ComKind::ID3DXBuffer), slot), 0); return;
    }
}

void D3D9Hle::set_render_state_fast(uint32_t state, uint32_t val) {
    if (state < render_states_.size()) {
        if (render_states_[state] == val) return;
        render_states_[state] = val;
    }
    if (state == 7) depth_.test_enabled = (val != 0);
    else if (state == 14) depth_.write_enabled = (val != 0);
    else if (state == 23) depth_.compare_func = static_cast<uint8_t>(val);
    else if (state == 15) alpha_test_enabled_ = (val != 0);
    else if (state == 22) cull_mode_ = static_cast<uint8_t>(val);
    else if (state == 24) alpha_ref_ = (val & 0xffu);
    else if (state == 25) alpha_func_ = (val >= 1u && val <= 8u) ? val : 8u;
    else if (state == 27) blend_.enabled = (val != 0);
    else if (state == 19) blend_.src_factor = static_cast<uint8_t>(val);
    else if (state == 20) blend_.dst_factor = static_cast<uint8_t>(val);
    else if (state == 171) blend_.op = static_cast<uint8_t>(val);
    if (rhi_) {
        if (state == 7 || state == 14 || state == 23) rhi_->set_depth_state(depth_);
        else if (state == 27 || state == 19 || state == 20 || state == 171) rhi_->set_blend_state(blend_);
        else if (state == 15 || state == 24 || state == 25 || state == 28 || state == 29 || state == 34 || state == 60) {
            ff_ps_dirty_ = true;
        }
    }
}

void D3D9Hle::set_tss_fast(uint32_t stage, uint32_t type, uint32_t val) {
    if (stage < tss_.size() && type < tss_[stage].size()) {
        if (tss_[stage][type] != val) {
            tss_[stage][type] = val;
            if ((stage == 0 || stage == 1) && type >= 1u && type <= 6u) {
                ff_ps_dirty_ = true;
            }
        }
    }
}

void D3D9Hle::set_sampler_fast(uint32_t samp, uint32_t type, uint32_t val) {
    if (samp < sampler_states_.size() && type < sampler_states_[samp].size()) {
        if (sampler_states_[samp][type] != val) {
            sampler_states_[samp][type] = val;
            if (rhi_) {
                if (type == 1u || type == 2u) {
                    rhi_->set_sampler_wrap(samp, static_cast<uint8_t>(sampler_states_[samp][1u]),
                                           static_cast<uint8_t>(sampler_states_[samp][2u]));
                } else if (type == 5u || type == 6u || type == 7u) {
                    const uint32_t mag = sampler_states_[samp][5u];
                    const uint32_t minf = sampler_states_[samp][6u];
                    const uint32_t mipf = sampler_states_[samp][7u];
                    rhi_->set_sampler_filter(samp, (mag == 1u || minf == 1u), (mipf == 0u));
                }
            }
        }
    }
}

void D3D9Hle::set_texture_fast(uint32_t stage, uint32_t tex_va) {
    if (stage < bound_tex_va_.size() && bound_tex_va_[stage] == tex_va) return;
    const uint32_t prev = (stage < bound_tex_va_.size()) ? bound_tex_va_[stage] : 0u;
    if (stage < bound_tex_va_.size()) bound_tex_va_[stage] = tex_va;
    ComObject* o = (tex_va != 0) ? lookup_obj(tex_va) : nullptr;
    if (rhi_) {
        rhi_->bind_texture(stage, o ? o->rhi_handle : 0);
        if ((stage == 0 || stage == 1) && ((prev == 0u) != (tex_va == 0u))) {
            ff_ps_dirty_ = true;
        }
    }
}

void D3D9Hle::set_vs_const_f_fast(uint32_t start, const float* data, uint32_t count) {
    if (rhi_ && start < 96u && count > 0u) {
        const uint32_t clamped = std::min(count, 96u - start);
        rhi_->set_vs_constants(start, data, clamped);
    }
}

void D3D9Hle::set_vs_const_f_va_fast(uint32_t start, uint32_t data_va, uint32_t count) {
    if (rhi_ && start < 96u && count > 0u) {
        const uint32_t clamped = std::min(count, 96u - start);
        if (arena_.in_bounds(data_va, static_cast<size_t>(clamped) * 16u)) {
            rhi_->set_vs_constants(start, reinterpret_cast<const float*>(arena_.ptr(data_va)), clamped);
        }
    }
}

void D3D9Hle::set_indices_fast(uint32_t ib_va) {
    ComObject* o = lookup_obj(ib_va);
    if (o && o->is_sysmem && o->rhi_handle == 0 && rhi_ && o->byte_size > 0 &&
        arena_.in_bounds(o->staging_va, o->byte_size)) {
        o->is_sysmem = false;
        o->rhi_handle = rhi_->create_buffer(o->byte_size, false, true);
        rhi_->update_buffer(o->rhi_handle, 0, arena_.ptr(o->staging_va), o->byte_size);
    }
    bound_ib_ = o ? o->rhi_handle : 0;
    bound_ib_32bit_ = (o && o->d3d_fmt == 102u);
}

void D3D9Hle::set_vs_fast(uint32_t vs_va) {
    bound_vs_ = vs_va;
    ComObject* o = (bound_vs_ != 0) ? lookup_obj(bound_vs_) : nullptr;
    const uint32_t new_id = o ? o->shader_id : 0u;
    if (new_id != bound_vs_id_) {
        bound_vs_id_ = new_id;
        ff_ps_dirty_ = true;
    }
}

void D3D9Hle::set_stream_source_fast(uint32_t /*stream*/, uint32_t vb_va, uint32_t /*offset*/, uint32_t stride) {
    ComObject* o = lookup_obj(vb_va);
    if (o && o->is_sysmem && o->rhi_handle == 0 && rhi_ && o->byte_size > 0 &&
        arena_.in_bounds(o->staging_va, o->byte_size)) {
        o->is_sysmem = false;
        o->rhi_handle = rhi_->create_buffer(o->byte_size, false, false);
        rhi_->update_buffer(o->rhi_handle, 0, arena_.ptr(o->staging_va), o->byte_size);
    }
    bound_vb_ = o ? o->rhi_handle : 0;
    bound_vb_stride_ = stride;
}

void D3D9Hle::draw_indexed_fast(uint32_t ptype, int32_t base_vertex, uint32_t start_index, uint32_t prim_count) {
    if (rhi_ && bound_vb_ && bound_ib_ && prim_count > 0) {
        if (ff_ps_dirty_) sync_ff_ps_constants();
        const bool flip_rtt_y = rendering_to_texture_ && rhi_->needs_rtt_y_flip();
        const int8_t yflip_key = flip_rtt_y ? 1 : 0;
        if (last_vs_yflip_ != yflip_key) {
            const float yflip[4] = {flip_rtt_y ? -1.0f : 1.0f, 0.0f, 0.0f, 0.0f};
            rhi_->set_vs_constants(96, yflip, 1);
            last_vs_yflip_ = yflip_key;
        }
        rhi_->set_cull_mode(cull_mode_, flip_rtt_y);
        rhi_->bind_shaders(rhi_->load_shader_pair(bound_vs_id_, bound_ps_id_));
        rhi::PrimitiveTopology topo = rhi::PrimitiveTopology::TriangleList;
        if (ptype == 5) topo = rhi::PrimitiveTopology::TriangleStrip;
        else if (ptype == 6) topo = rhi::PrimitiveTopology::TriangleFan;
        else if (ptype == 2) topo = rhi::PrimitiveTopology::LineList;
        const uint32_t icnt = prim_to_vert_count(ptype, prim_count);
        const rhi::VertexLayout layout = (bound_vs_id_ >= 100u) ? rhi::VertexLayout::Mesh7Vec4 : rhi::VertexLayout::UiSimple;
        rhi_->draw_indexed(topo, bound_vb_, bound_vb_stride_, bound_ib_, icnt, start_index, base_vertex, layout, bound_ib_32bit_);
    }
    ++draw_call_count_;
}

void D3D9Hle::register_pending_astc(uint32_t rgb_va, uint32_t alpha_va, packs::ZastTexture&& tex) {
    if (rgb_va == 0u) return;
    for (auto& e : pending_astc_) {
        if (e.rgb_va == rgb_va && e.alpha_va == alpha_va) {
            e.tex = std::move(tex);
            return;
        }
    }
    if (pending_astc_.size() >= 16u) {
        pending_astc_.erase(pending_astc_.begin());
    }
    pending_astc_.push_back(PendingAstcTex{rgb_va, alpha_va, std::move(tex)});
}

bool D3D9Hle::try_create_astc_texture_00483050(uint8_t* mem, uint32_t tex_obj_va, uint32_t w, uint32_t h,
                                               uint32_t rgb_va, uint32_t alpha_va, uint32_t mip_flag) {
    if (!rhi_ || !rhi_->supports_astc() || pending_astc_.empty() || rgb_va == 0u) return false;
    if (alpha_va == 1u || alpha_va == 2u) return false;
    if (!arena_.in_bounds(tex_obj_va, 0x20u)) return false;

    size_t match_idx = pending_astc_.size();
    for (size_t i = pending_astc_.size(); i > 0u; --i) {
        const auto& e = pending_astc_[i - 1u];
        if (e.rgb_va == rgb_va && e.alpha_va == alpha_va && e.tex.width == w && e.tex.height == h) {
            match_idx = i - 1u;
            break;
        }
    }
    if (match_idx == pending_astc_.size()) return false;

    packs::ZastTexture zast = std::move(pending_astc_[match_idx].tex);
    pending_astc_.erase(pending_astc_.begin() + static_cast<std::ptrdiff_t>(match_idx));

    const uint32_t dev_va = runtime::mem_r32(mem, 0x02d8b5ccu);
    if (dev_va == 0u) return false;

    if (runtime::mem_r32(mem, 0x02d8b72cu) == tex_obj_va) {
        runtime::mem_w32(mem, 0x02d8b72cu, 1u);
    }
    if (runtime::mem_r32(mem, 0x02d8b730u) == tex_obj_va) {
        runtime::mem_w32(mem, 0x02d8b730u, 1u);
    }

    const bool opaque_alpha = !zast.has_alpha || zast.all_pixels_opaque;
    const rhi::TextureHandle rh = rhi_->create_texture_mips(
        w, h, zast.mip_levels, rhi::TextureFormat::ASTC_4x4, opaque_alpha);
    if (rh == 0u) return false;

    rhi_->update_texture_mips(rh, zast.mip_data.data(), zast.mip_data.size(),
                              zast.mip_levels, zast.all_pixels_opaque);

    const uint32_t tex_va = alloc_com_object(ComKind::IDirect3DTexture9, 22);
    if (tex_va == 0u) {
        rhi_->destroy_texture(rh);
        return false;
    }
    ComObject& tobj = *lookup_obj(tex_va);
    tobj.width = w;
    tobj.height = h;
    tobj.d3d_fmt = (alpha_va != 0u) ? 21u : 23u;
    tobj.fmt = rhi::TextureFormat::ASTC_4x4;
    tobj.byte_size = static_cast<uint32_t>(zast.mip_data.size());
    tobj.rhi_handle = rh;
    ++created_textures_;

    runtime::mem_w32(mem, tex_obj_va + 0x00u, tex_va);
    runtime::mem_w32(mem, tex_obj_va + 0x04u, 0u);
    runtime::mem_w32(mem, tex_obj_va + 0x08u, w);
    runtime::mem_w32(mem, tex_obj_va + 0x0cu, h);
    runtime::mem_w32(mem, tex_obj_va + 0x10u, 0u);
    runtime::mem_w32(mem, tex_obj_va + 0x18u, 0u);
    const uint32_t fmt_code = (alpha_va != 0u)
        ? (runtime::mem_r32(mem, 0x005d8990u) * 100u + mip_flag * 10u + 2u)
        : (mip_flag * 10u + 1u);
    runtime::mem_w32(mem, tex_obj_va + 0x1cu, fmt_code);

    uint32_t slot_idx = 0xffffffffu;
    for (uint32_t i = 0; i < 0x640u; ++i) {
        if (runtime::mem_r32(mem, 0x02d85060u + 4u * i) == 0u) {
            runtime::mem_w32(mem, 0x02d85060u + 4u * i, 1u);
            slot_idx = i;
            break;
        }
    }
    runtime::mem_w32(mem, tex_obj_va + 0x14u, slot_idx);
    if (slot_idx < 0x640u) {
        // Pre-populate the game's D3DPOOL_DEFAULT VRAM slot so 3D binders
        // (sub_004823f0 / sub_00482cc0 / sub_00493070) bind the ASTC texture
        // directly instead of allocating a redundant RGBA8 copy + UpdateTexture.
        ++tobj.ref_count;
        const uint32_t accounted_bytes = static_cast<uint32_t>(zast.mip_data.size());
        runtime::mem_w32(mem, 0x02d89b60u + 4u * slot_idx, tex_va);
        runtime::mem_w32(mem, 0x02d88260u + 4u * slot_idx, accounted_bytes);
        runtime::mem_w32(mem, 0x02d86960u + 4u * slot_idx, 0u);
        runtime::mem_w32(mem, 0x02d8b820u, runtime::mem_r32(mem, 0x02d8b820u) + accounted_bytes);
    }
    return true;
}

} // namespace zweinx::hle
