#pragma once

#include "runtime/guest_cpu.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace zweinx::runtime {

using DrawRecompFnPtr = void (*)(GuestCtx* __restrict, uint8_t* __restrict, HleDispatcher* __restrict);

void fast_d3d9_set_rs(HleDispatcher* hle, uint32_t state, uint32_t val);
uint32_t fast_d3d9_get_rs(HleDispatcher* hle, uint32_t state);
void fast_d3d9_set_tss(HleDispatcher* hle, uint32_t stage, uint32_t type, uint32_t val);
void fast_d3d9_set_sampler(HleDispatcher* hle, uint32_t samp, uint32_t type, uint32_t val);
void fast_d3d9_set_texture(HleDispatcher* hle, uint32_t stage, uint32_t tex_va);
void fast_d3d9_set_vs_const_f(HleDispatcher* hle, uint32_t start, const float* data, uint32_t count);
void fast_d3d9_set_vs_const_f_va(HleDispatcher* hle, uint32_t start, uint32_t data_va, uint32_t count);
void fast_d3d9_set_indices(HleDispatcher* hle, uint32_t ib_va);
void fast_d3d9_set_vs(HleDispatcher* hle, uint32_t vs_va);
void fast_d3d9_set_stream_source(HleDispatcher* hle, uint32_t stream, uint32_t vb_va, uint32_t offset, uint32_t stride);
void fast_d3d9_draw_indexed(HleDispatcher* hle, uint32_t ptype, int32_t base_vertex, uint32_t start_index, uint32_t prim_count);
bool fast_d3d9_try_astc_00483050(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle);

// Direct COM-stack adapters replacing hot vtable dispatch_indirect sites in sub_00494d2c.
// Caller pushed stdcall arguments (without return address); callee pops all arguments and sets eax=0.
inline void fast_d3d9_com_set_vs_const_f(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle) {
    const uint32_t start = mem_r32(mem, ctx->esp + 4u);
    const uint32_t data_va = mem_r32(mem, ctx->esp + 8u);
    const uint32_t count = mem_r32(mem, ctx->esp + 12u);
    fast_d3d9_set_vs_const_f_va(hle, start, data_va, count);
    ctx->esp += 16u;
    ctx->eax = 0u;
}

inline void fast_d3d9_com_get_rs(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle) {
    const uint32_t state = mem_r32(mem, ctx->esp + 4u);
    const uint32_t dst_va = mem_r32(mem, ctx->esp + 8u);
    if (guest_in_bounds(dst_va, 4u)) {
        mem_w32(mem, dst_va, fast_d3d9_get_rs(hle, state));
    }
    ctx->esp += 12u;
    ctx->eax = 0u;
}

inline void fast_d3d9_com_set_rs(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle) {
    const uint32_t state = mem_r32(mem, ctx->esp + 4u);
    const uint32_t val = mem_r32(mem, ctx->esp + 8u);
    fast_d3d9_set_rs(hle, state, val);
    ctx->esp += 12u;
    ctx->eax = 0u;
}

inline void fast_d3d9_com_draw_indexed(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle) {
    const uint32_t ptype = mem_r32(mem, ctx->esp + 4u);
    const int32_t base_vtx = static_cast<int32_t>(mem_r32(mem, ctx->esp + 8u));
    const uint32_t start_idx = mem_r32(mem, ctx->esp + 20u);
    const uint32_t prim_cnt = mem_r32(mem, ctx->esp + 24u);
    fast_d3d9_draw_indexed(hle, ptype, base_vtx, start_idx, prim_cnt);
    ctx->esp += 28u;
    ctx->eax = 0u;
}

inline void draw_set_rs_cached(uint8_t* __restrict mem, HleDispatcher* __restrict hle, uint32_t state, uint32_t val) {
    const uint32_t va = 0x02d6fa40u + 4u * state;
    if (mem_r32(mem, va) != val) {
        fast_d3d9_set_rs(hle, state, val);
        mem_w32(mem, va, val);
    }
}

inline void draw_set_tss_cached(uint8_t* __restrict mem, HleDispatcher* __restrict hle, uint32_t stage, uint32_t type, uint32_t val) {
    const uint32_t va = 0x02d6fe40u + (stage << 10) + 4u * type;
    if (mem_r32(mem, va) != val) {
        fast_d3d9_set_tss(hle, stage, type, val);
        mem_w32(mem, va, val);
    }
}

inline void draw_set_sampler_cached(uint8_t* __restrict mem, HleDispatcher* __restrict hle, uint32_t stage, uint32_t type, uint32_t val) {
    const uint32_t va = 0x02d74040u + (stage << 10) + 4u * type;
    if (mem_r32(mem, va) != val) {
        fast_d3d9_set_sampler(hle, stage, type, val);
        mem_w32(mem, va, val);
    }
}

// Native replacements for state wrappers sub_004a8a6c / sub_004a8adc / sub_004a8b78 / sub_004a8b40.
inline void fast_sub_004a8a6c(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle) {
    const uint32_t stage = ctx->eax;
    const uint32_t type = ctx->edx;
    const uint32_t val = ctx->ecx;
    const uint32_t va = 0x02d6fe40u + (stage << 10) + 4u * type;
    if (mem_r32(mem, va) == val) {
        ctx->eax = 0u;
        set_flags_logic<uint32_t>(ctx, 0u);
    } else {
        fast_d3d9_set_tss(hle, stage, type, val);
        mem_w32(mem, va, val);
        ctx->eax = 1u;
    }
    ctx->ecx = ctx->esi;
    ctx->esp += 4u;
}

inline void fast_sub_004a8adc(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle) {
    const uint32_t stage = ctx->eax;
    const uint32_t type = ctx->edx;
    const uint32_t val = ctx->ecx;
    const uint32_t va = 0x02d74040u + (stage << 10) + 4u * type;
    if (mem_r32(mem, va) == val) {
        ctx->eax = 0u;
        set_flags_logic<uint32_t>(ctx, 0u);
    } else {
        fast_d3d9_set_sampler(hle, stage, type, val);
        mem_w32(mem, va, val);
        ctx->eax = 1u;
    }
    ctx->ecx = ctx->esi;
    ctx->esp += 4u;
}

inline void fast_sub_004a8b78(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle) {
    const uint32_t state = ctx->eax;
    const uint32_t val = ctx->edx;
    const uint32_t va = 0x02d6fa40u + 4u * state;
    if (mem_r32(mem, va) == val) {
        ctx->eax = 0u;
        set_flags_logic<uint32_t>(ctx, 0u);
    } else {
        fast_d3d9_set_rs(hle, state, val);
        mem_w32(mem, va, val);
        ctx->eax = 1u;
    }
    ctx->ecx = ctx->esi;
    ctx->esp += 4u;
}

inline void fast_sub_004a8b40(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle) {
    if (mem_r32(mem, 0x02d8b72cu) != 1u) {
        fast_d3d9_set_texture(hle, 0u, 0u);
        mem_w32(mem, 0x02d8b72cu, 1u);
    }
    ctx->esp += 4u;
}

inline void draw_call_clear_com(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle,
                                uint32_t dev, uint32_t rect_cnt, uint32_t rect_va, uint32_t flags,
                                uint32_t color, uint32_t z_bits, uint32_t stencil) {
    uint32_t rect_stack_va = 0u;
    if (rect_cnt != 0u && rect_va != 0u) {
        ctx->esp -= 16u;
        rect_stack_va = ctx->esp;
        std::memcpy(guest_write_ptr(mem, rect_stack_va, 16u), guest_read_ptr(mem, rect_va, 16u), 16u);
    }
    const uint32_t vtbl = mem_r32(mem, dev);
    const uint32_t ct = mem_r32(mem, vtbl + 0xacu);
    ctx->esp -= 28u;
    mem_w32(mem, ctx->esp + 0u, dev);
    mem_w32(mem, ctx->esp + 4u, rect_cnt);
    mem_w32(mem, ctx->esp + 8u, rect_stack_va);
    mem_w32(mem, ctx->esp + 12u, flags);
    mem_w32(mem, ctx->esp + 16u, color);
    mem_w32(mem, ctx->esp + 20u, z_bits);
    mem_w32(mem, ctx->esp + 24u, stencil);
    push32(ctx, mem, 0x004a895cu);
    hle->dispatch_indirect(*ctx, ct);
    if (rect_cnt != 0u && rect_va != 0u) {
        ctx->esp += 16u;
    }
}

inline uint32_t draw_exec_4a70dc_core(GuestCtx* __restrict ctx, uint8_t* __restrict mem,
                                      HleDispatcher* __restrict hle, uint32_t op, uint32_t p1, uint32_t p2) {
    const uint32_t dev = mem_r32(mem, 0x02d8b5ccu);
    if (dev == 0u) return 0u;
    switch (op) {
        case 0u: {
            static constexpr uint8_t kBlendTable[14][4] = {
                {1, 1, 5, 6},  // 0
                {1, 1, 5, 2},  // 1
                {1, 1, 1, 3},  // 2
                {1, 1, 1, 1},  // 3
                {1, 0, 2, 1},  // 4
                {1, 1, 1, 2},  // 5
                {1, 1, 3, 4},  // 6
                {1, 1, 1, 3},  // 7
                {1, 1, 1, 4},  // 8
                {1, 1, 2, 2},  // 9
                {1, 1, 1, 4},  // 10
                {1, 1, 9, 2},  // 11
                {1, 1, 10, 4}, // 12
                {1, 1, 9, 6},  // 13
            };
            const uint32_t old = mem_r32(mem, 0x005d8984u);
            mem_w32(mem, 0x005d8984u, p1);
            if (p1 <= 13u) {
                const auto& b = kBlendTable[p1];
                draw_set_rs_cached(mem, hle, 0x1du, b[0]);
                draw_set_rs_cached(mem, hle, 0x1bu, b[1]);
                draw_set_rs_cached(mem, hle, 0x13u, b[2]);
                draw_set_rs_cached(mem, hle, 0x14u, b[3]);
            }
            return old;
        }
        case 2u: {
            const uint32_t v = (p1 == 1u) ? 3u : ((p1 == 2u) ? 2u : 1u);
            draw_set_sampler_cached(mem, hle, 0u, 1u, v);
            draw_set_sampler_cached(mem, hle, 0u, 2u, v);
            return 1u;
        }
        case 3u: {
            if (p1 != 0u) {
                draw_set_rs_cached(mem, hle, 0x0fu, 1u);
                draw_set_rs_cached(mem, hle, 0x18u, p2);
                draw_set_rs_cached(mem, hle, 0x19u, 5u);
            } else {
                draw_set_rs_cached(mem, hle, 0x0fu, 0u);
            }
            return 1u;
        }
        case 4u:
            draw_call_clear_com(ctx, mem, hle, dev, 0u, 0u, 3u, p1, 0x3f800000u, 0u);
            return 1u;
        case 5u:
            draw_call_clear_com(ctx, mem, hle, dev, 1u, 0x0059d084u, 3u, p1, 0x3f800000u, 0u);
            return 1u;
        case 6u: {
            if (mem_r32(mem, 0x02d8b5acu) != 0u) {
                const uint32_t vtbl = mem_r32(mem, dev);
                push32(ctx, mem, dev);
                push32(ctx, mem, 0x004a8a3bu);
                hle->dispatch_indirect(*ctx, mem_r32(mem, vtbl + 0xa8u));
                if (ctx->halted) return 1u;
            }
            mem_w32(mem, 0x02d8b5acu, 0u);
            const uint32_t dev2 = mem_r32(mem, 0x02d8b5ccu);
            const uint32_t vtbl2 = mem_r32(mem, dev2);
            push32(ctx, mem, dev2);
            push32(ctx, mem, 0x004a785bu);
            hle->dispatch_indirect(*ctx, mem_r32(mem, vtbl2 + 0xa4u));
            if (ctx->halted) return 1u;
            mem_w32(mem, 0x02d8b5acu, 1u);
            return 1u;
        }
        case 7u: {
            const uint32_t f = (p1 != 0u) ? 2u : 1u;
            draw_set_sampler_cached(mem, hle, 0u, 5u, f);
            draw_set_sampler_cached(mem, hle, 0u, 6u, f);
            draw_set_sampler_cached(mem, hle, 1u, 5u, f);
            draw_set_sampler_cached(mem, hle, 1u, 6u, f);
            draw_set_sampler_cached(mem, hle, 0u, 7u, 1u);
            draw_set_sampler_cached(mem, hle, 1u, 7u, 1u);
            return 1u;
        }
        case 9u:
            draw_set_rs_cached(mem, hle, 0x0eu, (p1 != 0u) ? 1u : 0u);
            return 1u;
        case 10u: {
            if (p1 == 1u) {
                draw_set_rs_cached(mem, hle, 0x16u, 1u);
            } else if (p1 == 0u) {
                draw_set_rs_cached(mem, hle, 0x16u, (mem_r32(mem, 0x02d8b760u) != 0u) ? 2u : 3u);
            } else if (p1 == 2u) {
                draw_set_rs_cached(mem, hle, 0x16u, (mem_r32(mem, 0x02d8b760u) != 0u) ? 3u : 2u);
            }
            return 1u;
        }
        case 11u: {
            const float zf = static_cast<float>(static_cast<int32_t>(p1)) * mem_rf32(mem, 0x005ab2d4u);
            uint32_t z_bits = 0u;
            std::memcpy(&z_bits, &zf, 4u);
            draw_call_clear_com(ctx, mem, hle, dev, 0u, 0u, 2u, 0u, z_bits, 0u);
            return 1u;
        }
        case 12u:
            draw_set_rs_cached(mem, hle, 0x07u, (p1 != 0u) ? 1u : 0u);
            return 1u;
        case 13u:
            draw_call_clear_com(ctx, mem, hle, dev, 1u, 0x0059d074u, 3u, p1, 0x3f800000u, 0u);
            return 1u;
        case 14u:
            if (p1 == 0u) draw_set_rs_cached(mem, hle, 0x17u, 4u);
            else if (p1 == 2u) draw_set_rs_cached(mem, hle, 0x17u, 5u);
            return 1u;
        case 15u:
            draw_set_rs_cached(mem, hle, 0x1cu, p1);
            if (p1 != 0u) draw_set_rs_cached(mem, hle, 0x22u, p2);
            draw_set_rs_cached(mem, hle, 0x8cu, 0u);
            draw_set_rs_cached(mem, hle, 0x23u, 0u);
            return 1u;
        case 19u:
            draw_set_rs_cached(mem, hle, 0x17u, (p1 != 0u) ? 8u : 4u);
            return 1u;
        case 20u:
        case 21u:
        case 22u:
        case 23u:
        case 24u:
            draw_call_clear_com(ctx, mem, hle, dev, 1u, 0x0059d064u - (op - 20u) * 0x10u, 3u, p1, 0x3f800000u, 0u);
            return 1u;
        case 32u:
            draw_set_rs_cached(mem, hle, 0x0fu, (p1 != 0u) ? 0u : 1u);
            return 1u;
        case 33u:
            draw_call_clear_com(ctx, mem, hle, dev, 0u, 0u, 1u, p1, 0x3f800000u, 0u);
            return 1u;
        default:
            return 1u;
    }
}

inline void fast_sub_004a70dc(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle) {
    const uint32_t ret = draw_exec_4a70dc_core(ctx, mem, hle, ctx->eax, ctx->edx, ctx->ecx);
    if (ctx->halted) return;
    ctx->eax = ret;
    ctx->esp += 4u;
}

inline void draw_transpose_mat4(const float s[16], float d[16]) {
#if defined(__aarch64__)
    const float32x4_t r0 = vld1q_f32(s + 0);
    const float32x4_t r1 = vld1q_f32(s + 4);
    const float32x4_t r2 = vld1q_f32(s + 8);
    const float32x4_t r3 = vld1q_f32(s + 12);
    const float32x4x2_t t0 = vzipq_f32(r0, r2);
    const float32x4x2_t t1 = vzipq_f32(r1, r3);
    const float32x4x2_t c01 = vzipq_f32(t0.val[0], t1.val[0]);
    const float32x4x2_t c23 = vzipq_f32(t0.val[1], t1.val[1]);
    vst1q_f32(d + 0, c01.val[0]);
    vst1q_f32(d + 4, c01.val[1]);
    vst1q_f32(d + 8, c23.val[0]);
    vst1q_f32(d + 12, c23.val[1]);
#else
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) d[c * 4 + r] = s[r * 4 + c];
    }
#endif
}

inline void draw_mul_mat4(const float a[16], const float b[16], float out[16]) {
#if defined(__aarch64__)
    const float32x4_t b0 = vld1q_f32(b + 0);
    const float32x4_t b1 = vld1q_f32(b + 4);
    const float32x4_t b2 = vld1q_f32(b + 8);
    const float32x4_t b3 = vld1q_f32(b + 12);
    for (int r = 0; r < 4; ++r) {
        const float* ar = a + r * 4;
        float32x4_t acc = vmulq_n_f32(b0, ar[0]);
        acc = vfmaq_n_f32(acc, b1, ar[1]);
        acc = vfmaq_n_f32(acc, b2, ar[2]);
        acc = vfmaq_n_f32(acc, b3, ar[3]);
        vst1q_f32(out + r * 4, acc);
    }
#else
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            out[r * 4 + c] = a[r * 4 + 0] * b[0 + c] + a[r * 4 + 1] * b[4 + c] +
                             a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
        }
    }
#endif
}

inline void draw_norm3(const float v[3], float out[3]) {
    const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len != 0.0f) {
        const float inv = 1.0f / len;
        out[0] = v[0] * inv;
        out[1] = v[1] * inv;
        out[2] = v[2] * inv;
    } else {
        out[0] = out[1] = out[2] = 0.0f;
    }
}

// Batched 8-bone palette upload (24 consecutive vec4s starting at c11) replacing 8 COM calls.
inline void fast_upload_8_bones_from_world(uint8_t* __restrict mem, HleDispatcher* __restrict hle,
                                           uint32_t mesh, int32_t submesh, const float world_T[12]) {
    const uint32_t bone_map_va = mem_r32(mem, mesh + 0x44u) + static_cast<uint32_t>(submesh) * 16u;
    const uint32_t bone_pal_va = mem_r32(mem, mesh + 0x40u);
    int16_t bmap[8];
    std::memcpy(bmap, guest_read_ptr(mem, bone_map_va, 16u), 16u);
    float bones[96];
    for (int k = 0; k < 8; ++k) {
        const int32_t slot = (static_cast<int32_t>(bmap[k]) - 3) / 3;
        if (slot < 0) {
            std::memcpy(bones + k * 12, world_T, 48u);
        } else {
            std::memcpy(bones + k * 12, guest_read_ptr(mem, bone_pal_va + static_cast<uint32_t>(slot) * 48u, 48u), 48u);
        }
    }
    fast_d3d9_set_vs_const_f(hle, 0x0bu, bones, 24u);
}

inline void fast_upload_8_bones_direct(uint8_t* __restrict mem, HleDispatcher* __restrict hle,
                                       uint32_t mesh, int32_t submesh, uint32_t world_va) {
    const uint32_t bone_map_va = mem_r32(mem, mesh + 0x44u) + static_cast<uint32_t>(submesh) * 16u;
    const uint32_t bone_pal_va = mem_r32(mem, mesh + 0x40u);
    int16_t bmap[8];
    std::memcpy(bmap, guest_read_ptr(mem, bone_map_va, 16u), 16u);
    float world_T[16];
    bool have_world_T = false;
    float bones[96];
    for (int k = 0; k < 8; ++k) {
        const int32_t slot = (static_cast<int32_t>(bmap[k]) - 3) / 3;
        if (slot < 0) {
            if (!have_world_T) {
                float w[16]{};
                if (guest_in_bounds(world_va, 64u)) std::memcpy(w, guest_read_ptr(mem, world_va, 64u), 64u);
                draw_transpose_mat4(w, world_T);
                have_world_T = true;
            }
            std::memcpy(bones + k * 12, world_T, 48u);
        } else {
            std::memcpy(bones + k * 12, guest_read_ptr(mem, bone_pal_va + static_cast<uint32_t>(slot) * 48u, 48u), 48u);
        }
    }
    fast_d3d9_set_vs_const_f(hle, 0x0bu, bones, 24u);
}

// Bit-exact full native rewrite of sub_004aa160 (shadow/depth mesh renderer).
inline void fast_sub_004aa160_dispatch(GuestCtx* __restrict ctx, uint8_t* __restrict mem,
                                       HleDispatcher* __restrict hle,
                                       DrawRecompFnPtr fn_4a8c2c, DrawRecompFnPtr fn_402410) {
    const uint32_t orig_esp = ctx->esp;
    const uint32_t mesh = ctx->ecx;
    if (static_cast<int32_t>(mem_r32(mem, mesh)) < 0) {
        ctx->eax = 0u;
        set_flags_logic<uint32_t>(ctx, 0u);
        ctx->esp = orig_esp + 68u;
        return;
    }

    uint32_t args[16];
    std::memcpy(args, guest_read_ptr(mem, orig_esp + 4u, sizeof(args)), sizeof(args));
    const uint32_t world_va = args[0];
    const uint32_t mat_b_va = args[1];
    const uint32_t mat_c_va = args[2];
    const uint32_t mode = args[3];
    float light_dir[3], color4[4], scale_param, fade;
    std::memcpy(light_dir, &args[4], 12u);
    const uint32_t tex_id = args[7];
    std::memcpy(&scale_param, &args[8], 4u);
    std::memcpy(color4, &args[9], 16u);
    std::memcpy(&fade, &args[15], 4u);

    float world[16]{}, mat_b[16]{}, mat_c[16]{};
    if (guest_in_bounds(world_va, 64u)) std::memcpy(world, guest_read_ptr(mem, world_va, 64u), 64u);
    if (guest_in_bounds(mat_b_va, 64u)) std::memcpy(mat_b, guest_read_ptr(mem, mat_b_va, 64u), 64u);
    if (guest_in_bounds(mat_c_va, 64u)) std::memcpy(mat_c, guest_read_ptr(mem, mat_c_va, 64u), 64u);

    float trans5[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 5.0f, 1.0f,
    };
    float d8[16], d8b[16], mat_c_T[16], mat_b_T[16], world_T[16], d8b_T[16];
    draw_mul_mat4(world, trans5, d8);
    draw_mul_mat4(d8, mat_b, d8b);
    draw_transpose_mat4(mat_c, mat_c_T);
    draw_transpose_mat4(mat_b, mat_b_T);
    draw_transpose_mat4(world, world_T);
    draw_transpose_mat4(d8b, d8b_T);

    fast_d3d9_set_vs_const_f(hle, 0x5cu, mat_c_T, 4u);
    fast_d3d9_set_vs_const_f(hle, 0x00u, mat_b_T, 4u);
    fast_d3d9_set_vs_const_f(hle, 0x08u, world_T, 3u);
    fast_d3d9_set_vs_const_f(hle, 0x0cu, d8b_T, 4u);

    const bool is_skinned = (mem_r8(mem, mesh + 4u) != 0u);
    uint32_t vs_idx = 0u;
    const float fade_v = mem_rf32(mem, 0x005ab334u) - fade;
    const float c91[4] = {fade_v, fade_v, fade_v, 0.0f};
    if (mode == 0xfffffc19u) {
        vs_idx = is_skinned ? 1u : 7u;
        draw_exec_4a70dc_core(ctx, mem, hle, 3u, 1u, 1u);
        draw_set_rs_cached(mem, hle, 0x16u, 1u);
        draw_set_rs_cached(mem, hle, 0x8du, 1u);
        draw_set_rs_cached(mem, hle, 0x91u, 1u);
        draw_set_tss_cached(mem, hle, 0u, 4u, 4u);
        draw_set_tss_cached(mem, hle, 0u, 5u, 2u);
        draw_set_tss_cached(mem, hle, 0u, 6u, 0u);
        draw_set_tss_cached(mem, hle, 0u, 1u, 4u);
        draw_set_tss_cached(mem, hle, 0u, 2u, 2u);
        draw_set_tss_cached(mem, hle, 0u, 3u, 0u);
        fast_d3d9_set_vs_const_f(hle, 4u, color4, 1u);
        fast_d3d9_set_vs_const_f(hle, 0x5bu, c91, 1u);
        const float c5[4] = {0.1f, mem_rf32(mem, 0x005ab31cu) * scale_param, light_dir[2] - mem_rf32(mem, 0x005ab320u), 1.0f};
        const float c6[4] = {light_dir[0], light_dir[1], light_dir[2] + mem_rf32(mem, 0x005ab328u), 0.0f};
        fast_d3d9_set_vs_const_f(hle, 5u, c5, 1u);
        fast_d3d9_set_vs_const_f(hle, 6u, c6, 1u);
    } else {
        vs_idx = is_skinned ? 1u : 6u;
        draw_exec_4a70dc_core(ctx, mem, hle, 3u, 1u, 0xfu);
        draw_set_tss_cached(mem, hle, 0u, 4u, 2u);
        draw_set_tss_cached(mem, hle, 0u, 5u, 2u);
        draw_set_tss_cached(mem, hle, 0u, 6u, 0u);
        draw_set_tss_cached(mem, hle, 0u, 1u, 2u);
        draw_set_tss_cached(mem, hle, 0u, 2u, 2u);
        draw_set_tss_cached(mem, hle, 0u, 3u, 0u);
        draw_set_tss_cached(mem, hle, 1u, 4u, 1u);
        draw_set_tss_cached(mem, hle, 1u, 1u, 1u);
        fast_d3d9_set_vs_const_f(hle, 4u, color4, 1u);
        fast_d3d9_set_vs_const_f(hle, 0x5bu, c91, 1u);
        const float c5x = std::fmax(mem_rf32(mem, 0x005ab334u), color4[3] / mem_rf32(mem, 0x005ab30cu)) * 0.1f + mem_rf32(mem, 0x005ab310u);
        const float c5[4] = {c5x, mem_rf32(mem, 0x005ab314u) * scale_param, -0.1f, 0.0f};
        const float c6[4] = {light_dir[0], light_dir[1], light_dir[2] + mem_rf32(mem, 0x005ab324u), 0.0f};
        fast_d3d9_set_vs_const_f(hle, 5u, c5, 1u);
        fast_d3d9_set_vs_const_f(hle, 6u, c6, 1u);
    }

    // Call sub_004a8c2c(eax=mesh_id, edx=&vb_va, ecx=&ib_va) using 8 bytes of guest scratch stack
    ctx->esp -= 8u;
    const uint32_t vb_slot_va = ctx->esp;
    const uint32_t ib_slot_va = ctx->esp + 4u;
    mem_w32(mem, vb_slot_va, 0u);
    mem_w32(mem, ib_slot_va, 0u);
    ctx->eax = mem_r32(mem, mesh);
    ctx->edx = vb_slot_va;
    ctx->ecx = ib_slot_va;
    push32(ctx, mem, 0x004aaae5u);
    fn_4a8c2c(ctx, mem, hle);
    if (ctx->halted) return;
    const uint32_t ok_res = ctx->eax;
    const uint32_t vb_va = mem_r32(mem, vb_slot_va);
    const uint32_t ib_va = mem_r32(mem, ib_slot_va);
    ctx->esp += 8u;

    if (ok_res == 0u) {
        ctx->eax = 0u;
        set_flags_logic<uint32_t>(ctx, 0u);
        ctx->esp = orig_esp + 68u;
        return;
    }

    fast_d3d9_set_indices(hle, ib_va);
    const int32_t slot_76c = static_cast<int32_t>(mem_r32(mem, 0x02d8b76cu));
    const uint32_t vs_va = mem_r32(mem, static_cast<uint32_t>(slot_76c * 0x118) + 4u * vs_idx + 0x02d6a000u);
    fast_d3d9_set_vs(hle, vs_va);
    fast_d3d9_set_stream_source(hle, static_cast<uint32_t>(slot_76c), vb_va, 0u, 0x70u);
    const int32_t next_76c = slot_76c + 1;
    mem_w32(mem, 0x02d8b76cu, (next_76c > 0) ? 0u : static_cast<uint32_t>(next_76c));

    // Bind texture via sub_00402410(tex_id)
    push32(ctx, mem, tex_id);
    push32(ctx, mem, 0x004aac0du);
    fn_402410(ctx, mem, hle);
    if (ctx->halted) return;
    ctx->esp += 4u;

    // Camera / culling vectors
    float wpos[3] = {world[12], world[13], world[14]};
    if (wpos[0] == 0.0f) wpos[0] = 0.0f;
    if (wpos[1] == 0.0f) wpos[1] = 0.0f;
    if (wpos[2] == 0.0f) wpos[2] = 0.0f;
    float g_8fc[3], g_8ec[3];
    std::memcpy(g_8fc, guest_read_ptr(mem, 0x02d8b8fcu, 12u), 12u);
    std::memcpy(g_8ec, guest_read_ptr(mem, 0x02d8b8ecu, 12u), 12u);
    float raw_dir[3] = {g_8fc[0] - g_8ec[0], g_8fc[1] - g_8ec[1], g_8fc[2] - g_8ec[2]};
    float cam_dir[3];
    draw_norm3(raw_dir, cam_dir);
    const float eye_local[3] = {
        (g_8ec[0] - wpos[0]) - cam_dir[0] * 300.0f,
        (g_8ec[1] - wpos[1]) - cam_dir[1] * 300.0f,
        (g_8ec[2] - wpos[2]) - cam_dir[2] * 300.0f,
    };
    const float dot_thresh = mem_rf32(mem, 0x005d89c8u) - mem_rf32(mem, 0x005ab308u);
    const double cull_scale = mem_rf64(mem, 0x005aad38u);
    const float z_half_mul = mem_rf32(mem, 0x005ab330u);

    const int32_t count50 = static_cast<int32_t>(mem_r32(mem, mesh + 0x50u));
    const int32_t limit4c = static_cast<int32_t>(mem_r32(mem, mesh + 0x4cu));
    const int32_t max_sub = (count50 < limit4c) ? count50 : limit4c;
    const uint32_t arr18 = mem_r32(mem, mesh + 0x18u);
    const uint32_t arr20 = mem_r32(mem, mesh + 0x20u);
    const uint32_t arr24 = mem_r32(mem, mesh + 0x24u);
    const uint32_t arr28 = mem_r32(mem, mesh + 0x28u);
    const uint32_t arr2c = mem_r32(mem, mesh + 0x2cu);
    const uint32_t arr30 = mem_r32(mem, mesh + 0x30u);
    const uint32_t arr34 = mem_r32(mem, mesh + 0x34u);
    const uint32_t arr3c = mem_r32(mem, mesh + 0x3cu);

    uint32_t culled_cnt = 0u;
    uint32_t drawn_verts_add = 0u;
    int32_t i = static_cast<int32_t>(mem_r32(mem, mesh + 0x48u) + mem_r32(mem, 0x02d8b848u));
    while (i < max_sub) {
        int32_t end_i = i;
        uint32_t merged = 0u;
        const uint32_t v_start_i = mem_r32(mem, arr24 + 4u * static_cast<uint32_t>(i));
        const uint32_t v_end_i = mem_r32(mem, arr28 + 4u * static_cast<uint32_t>(i));
        if (static_cast<int32_t>(v_end_i - v_start_i) <= 0) {
            ++i;
            continue;
        }

        bool skip_draw = false;
        if (mem_r8(mem, arr34 + static_cast<uint32_t>(end_i)) != 0u) {
            for (;;) {
                float box[8];
                std::memcpy(box, guest_read_ptr(mem, arr3c + static_cast<uint32_t>(end_i) * 32u, 32u), 32u);
                const float cx = (box[0] + box[4]) * 0.5f;
                const float cy = (box[1] + box[5]) * 0.5f;
                const float cz = (box[2] + box[6]) * 0.5f;
                const float wx = cx + wpos[0], wy = cy + wpos[1], wz = cz + wpos[2];
                const float sx = box[4] - box[0], sy = box[5] - box[1], sz = box[6] - box[2];
                const float dx_l = light_dir[0] - wx, dy_l = light_dir[1] - wy, dz_l = light_dir[2] - wz;
                const float dist2_l = dx_l * dx_l + dy_l * dy_l + dz_l * dz_l;
                const float diag2 = sx * sx + sy * sy + sz * sz;

                bool culled = (static_cast<double>(dist2_l * scale_param) > static_cast<double>(diag2) * cull_scale);
                if (!culled) {
                    const float ex = cx - eye_local[0], ey = cy - eye_local[1], ez = cz - eye_local[2];
                    float n[3];
                    const float v0[3] = {ex, ey, ez};
                    draw_norm3(v0, n);
                    if (dot_thresh > (cam_dir[0] * n[0] + cam_dir[1] * n[1] + cam_dir[2] * n[2])) {
                        const float hz = sz * z_half_mul;
                        const float v1[3] = {ex, ey, ez - hz};
                        draw_norm3(v1, n);
                        if (dot_thresh > (cam_dir[0] * n[0] + cam_dir[1] * n[1] + cam_dir[2] * n[2])) {
                            const float v2[3] = {ex, ey, ez + hz};
                            draw_norm3(v2, n);
                            if (dot_thresh > (cam_dir[0] * n[0] + cam_dir[1] * n[1] + cam_dir[2] * n[2])) {
                                culled = true;
                            }
                        }
                    }
                }

                if (culled) {
                    ++culled_cnt;
                    if (end_i == i) {
                        skip_draw = true;
                        break;
                    }
                    --end_i;
                    merged = 1u;
                    break;
                }

                if (merged == 0u && (end_i + 1) <= (count50 - 1) &&
                    mem_r32(mem, arr18 + 4u * static_cast<uint32_t>(end_i)) == mem_r32(mem, arr18 + 4u * static_cast<uint32_t>(end_i + 1)) &&
                    mem_r32(mem, arr20 + 4u * static_cast<uint32_t>(end_i)) == mem_r32(mem, arr20 + 4u * static_cast<uint32_t>(end_i + 1))) {
                    ++end_i;
                    continue;
                }
                break;
            }
        }

        if (skip_draw) {
            ++i;
            continue;
        }

        if (is_skinned) {
            fast_upload_8_bones_from_world(mem, hle, mesh, i, world_T);
        }

        const uint32_t idx_start = mem_r32(mem, arr2c + 4u * static_cast<uint32_t>(i));
        const uint32_t idx_end = mem_r32(mem, arr30 + 4u * static_cast<uint32_t>(end_i));
        const int32_t prim_cnt = static_cast<int32_t>(idx_end - idx_start) / 3;
        fast_d3d9_draw_indexed(hle, 4u, 0, idx_start, static_cast<uint32_t>(prim_cnt));

        drawn_verts_add += (v_end_i - v_start_i);
        i = end_i + static_cast<int32_t>(merged) + 1;
    }

    if (culled_cnt != 0u) mem_w32(mem, 0x02d8b934u, mem_r32(mem, 0x02d8b934u) + culled_cnt);
    if (drawn_verts_add != 0u) mem_w32(mem, 0x02d8b82cu, mem_r32(mem, 0x02d8b82cu) + drawn_verts_add);

    draw_set_tss_cached(mem, hle, 0u, 4u, 4u);
    draw_exec_4a70dc_core(ctx, mem, hle, 0x0fu, 0u, 0u);

    ctx->eax = 0u;
    set_flags_logic<uint32_t>(ctx, 0u);
    ctx->esp = orig_esp + 68u;
}

// Native submesh culling + coalescing loop for sub_00494d2c (L_004a3d41..L_004a4326).
// Returns: 0 = culled single submesh (-> goto L_004a6149), 1 = draw [start_i..end_i] (-> goto L_004a4326).
inline int fast_sub_00494d2c_cull_submeshes(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t mesh = mem_r32(mem, ctx->ebp - 0x39f4u);
    const int32_t start_i = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x39ecu));
    int32_t end_i = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x3540u));
    uint32_t merged = mem_r32(mem, ctx->ebp - 0x35e4u);
    const int32_t max_end = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x360cu));
    const uint32_t pass_mode = mem_r32(mem, ctx->ebx + 0x10u);
    const uint32_t shader_mode = mem_r32(mem, ctx->ebp - 0x3998u);
    const float dist_41 = static_cast<float>(static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x3640u)));
    const float dist_40 = static_cast<float>(static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x363cu)));
    const float dist_pass9 = mem_rf32(mem, 0x005ab2c8u);
    const float dot_thresh = mem_rf32(mem, 0x005d89c8u);
    const float z_half_mul = mem_rf32(mem, 0x005ab214u);

    float eye_local[3], view_dir[3];
    std::memcpy(eye_local, guest_read_ptr(mem, ctx->ebp - 0x2da8u, 12u), 12u);
    std::memcpy(view_dir, guest_read_ptr(mem, ctx->ebp - 0x2de8u, 12u), 12u);

    const uint32_t arr3c = mem_r32(mem, mesh + 0x3cu);
    const uint32_t arr38 = mem_r32(mem, mesh + 0x38u);
    const uint32_t arr18 = mem_r32(mem, mesh + 0x18u);
    const uint32_t arr20 = mem_r32(mem, mesh + 0x20u);
    const bool is_skinned = (mem_r8(mem, mesh + 4u) != 0u);
    const bool has_clip_box = (mem_r32(mem, 0x02d8b874u) != 0u);
    const bool has_flag_868 = (mem_r32(mem, 0x02d8b868u) != 0u);
    float cmin[3]{}, cmax[3]{};
    if (has_clip_box) {
        std::memcpy(cmin, guest_read_ptr(mem, 0x02d8b87cu, 12u), 12u);
        std::memcpy(cmax, guest_read_ptr(mem, 0x02d8b88cu, 12u), 12u);
    }

    for (;;) {
        float box[8];
        std::memcpy(box, guest_read_ptr(mem, arr3c + static_cast<uint32_t>(end_i) * 32u, 32u), 32u);
        const float cx = (box[0] + box[4]) * 0.5f;
        const float cy = (box[1] + box[5]) * 0.5f;
        const float cz = (box[2] + box[6]) * 0.5f;
        const float dx = cx - eye_local[0], dy = cy - eye_local[1], dz = cz - eye_local[2];

        const float rad_flag = mem_rf32(mem, arr38 + static_cast<uint32_t>(end_i) * 16u + 0xcu);
        if (rad_flag > 0.0f) {
            bool culled = false;
            const float len2 = dx * dx + dy * dy + dz * dz;
            if (pass_mode == 9u && len2 > dist_pass9) {
                culled = true;
            } else if ((shader_mode & ~2u) == 0x41u && len2 > dist_41) {
                culled = true;
            } else if ((shader_mode & ~2u) == 0x40u && dist_40 > len2) {
                culled = true;
            }

            if (!culled) {
                float n[3];
                const float v0[3] = {dx, dy, dz};
                draw_norm3(v0, n);
                if (dot_thresh > (view_dir[0] * n[0] + view_dir[1] * n[1] + view_dir[2] * n[2])) {
                    const float hz = (box[6] - box[2]) * z_half_mul;
                    const float v1[3] = {dx, dy, dz - hz};
                    draw_norm3(v1, n);
                    if (dot_thresh > (view_dir[0] * n[0] + view_dir[1] * n[1] + view_dir[2] * n[2])) {
                        const float v2[3] = {dx, dy, dz + hz};
                        draw_norm3(v2, n);
                        if (dot_thresh > (view_dir[0] * n[0] + view_dir[1] * n[1] + view_dir[2] * n[2])) {
                            culled = true;
                        }
                    }
                }
            }

            if (!culled && has_clip_box) {
                if (box[0] > cmax[0] || box[1] > cmax[1] || box[2] > cmax[2] ||
                    cmin[0] > box[4] || cmin[1] > box[5] || cmin[2] > box[6]) {
                    culled = true;
                }
            }

            if (!culled && has_flag_868) {
                if ((mem_r8(mem, arr20 + 4u * static_cast<uint32_t>(end_i)) & 6u) != 0u) {
                    culled = true;
                }
            }

            if (culled) {
                mem_w32(mem, 0x02d8b934u, mem_r32(mem, 0x02d8b934u) + 1u);
                if (end_i == start_i) {
                    mem_w32(mem, ctx->ebp - 0x3540u, static_cast<uint32_t>(end_i));
                    return 0;
                }
                --end_i;
                merged = 1u;
                mem_w32(mem, ctx->ebp - 0x3540u, static_cast<uint32_t>(end_i));
                mem_w32(mem, ctx->ebp - 0x35e4u, merged);
                return 1;
            }
        }

        if (merged == 0u && !is_skinned && (end_i + 1) <= max_end) {
            const uint32_t m0 = mem_r32(mem, arr18 + 4u * static_cast<uint32_t>(end_i));
            const uint32_t m1 = mem_r32(mem, arr18 + 4u * static_cast<uint32_t>(end_i + 1));
            bool can_merge = false;
            if (has_flag_868 &&
                mem_r8(mem, 0x006248c8u + m0 * 60u) == 0u &&
                mem_r8(mem, 0x006248c8u + m1 * 60u) == 0u) {
                can_merge = true;
            } else if (m0 == m1 &&
                       mem_r32(mem, arr20 + 4u * static_cast<uint32_t>(end_i)) ==
                       mem_r32(mem, arr20 + 4u * static_cast<uint32_t>(end_i + 1))) {
                can_merge = true;
            }
            if (can_merge) {
                ++end_i;
                continue;
            }
        }

        mem_w32(mem, ctx->ebp - 0x3540u, static_cast<uint32_t>(end_i));
        mem_w32(mem, ctx->ebp - 0x35e4u, merged);
        return 1;
    }
}

// Portable TV pass in sub_00531bc4 saves/restores 0x2f2ac00 (VP) but leaves eye/lookat/W/P/V
// overwritten with the TV camera, causing 30 Hz culling flicker on odd 60 FPS frames that skip L_005291ec.
struct PortableTvCameraGuard {
    uint8_t* mem;
    uint8_t eye_lookat[32]; // 0x02d8b8ec (16B eye) + 0x02d8b8fc (16B lookat)
    uint8_t world_mat[64];  // 0x02f2ab00 (64B world)
    uint8_t proj_view[128]; // 0x02f2ab80 (64B proj) + 0x02f2abc0 (64B view)

    explicit PortableTvCameraGuard(uint8_t* m) noexcept : mem(m) {
        std::memcpy(eye_lookat, guest_read_ptr(mem, 0x02d8b8ecu, sizeof(eye_lookat)), sizeof(eye_lookat));
        std::memcpy(world_mat, guest_read_ptr(mem, 0x02f2ab00u, sizeof(world_mat)), sizeof(world_mat));
        std::memcpy(proj_view, guest_read_ptr(mem, 0x02f2ab80u, sizeof(proj_view)), sizeof(proj_view));
    }

    ~PortableTvCameraGuard() noexcept {
        std::memcpy(guest_write_ptr(mem, 0x02d8b8ecu, sizeof(eye_lookat)), eye_lookat, sizeof(eye_lookat));
        std::memcpy(guest_write_ptr(mem, 0x02f2ab00u, sizeof(world_mat)), world_mat, sizeof(world_mat));
        std::memcpy(guest_write_ptr(mem, 0x02f2ab80u, sizeof(proj_view)), proj_view, sizeof(proj_view));
    }
};

// L_005282c8 runs strictly at 30 Hz for <=60 FPS; zero [0x36260e0] after 0x0052c1db
// so 60 Hz counter toggling cannot phase-lock [0x36260e0]==1 on every 30 Hz logic tick.
inline void normalize_30hz_subgate_0052c201(uint8_t* __restrict mem) noexcept {
    if (mem_r32(mem, 0x005da694u) <= 60u) {
        mem_w32(mem, 0x036260e0u, 0u);
    }
}

// sub_00530220 gates manual camera rotation & reset (L_005303bc) behind the unused dev flag 0x36262a8.
// Allow manual horizontal orbit and recenter during active gameplay while respecting cutscenes,
// menus, dialogue, gadgets, zone transitions, and fixed-camera zones (0x2d0366c checked at 0x0053032c).
inline bool allow_manual_camera_0053031f(uint8_t* __restrict mem) noexcept {
    if (mem_r32(mem, 0x036262a8u) != 0u) return true;
    return mem_r8(mem, 0x036263a0u) == 0u &&
           mem_r32(mem, 0x036261bcu) == 0u &&
           mem_r32(mem, 0x036261c4u) == 0u &&
           mem_r32(mem, 0x03626370u) == 0u &&
           mem_r32(mem, 0x0362635cu) == 0u;
}

// L_005303dd originally hardcoded slot 0 (0x34a22a4, Ragna) for camera reset.
// Index the active party slot [0x2d03674] * 0x2490 so recenter aligns behind Alwen as well.
inline float active_player_camera_reset_yaw_005303dd(uint8_t* __restrict mem) noexcept {
    const uint32_t slot = mem_r32(mem, 0x02d03674u);
    const uint32_t offset = (slot < 4u) ? (slot * 0x2490u) : 0u;
    return -mem_rf32(mem, 0x034a22a4u + offset);
}

// Latches a brief StickR click across enough 60 Hz frames (~400 ms = 12 ticks at 30 Hz) for the
// game's smoothed camera lerp (0.25/tick) to converge behind the player on a single press, while
// suppressing thumb-release micro-deflections on the right stick.
struct SwitchCameraStickLatch {
    static constexpr uint32_t kRecenterFrames = 24u;
    static constexpr uint32_t kReleaseGuardFrames = 8u;
    uint32_t recenter_frames = 0u;
    uint32_t wobble_guard_frames = 0u;

    uint32_t update(bool stick_r_down, bool stick_r_held, float rstick_x) noexcept {
        if (stick_r_down || stick_r_held) {
            recenter_frames = kRecenterFrames;
            wobble_guard_frames = kReleaseGuardFrames;
            return (1u << 8) | (1u << 9);
        }
        if (wobble_guard_frames > 0u) {
            --wobble_guard_frames;
        }
        if (recenter_frames > 0u) {
            if (wobble_guard_frames == 0u && std::fabs(rstick_x) > 0.55f) {
                recenter_frames = 0u;
            } else {
                --recenter_frames;
                return (1u << 8) | (1u << 9);
            }
        }
        if (wobble_guard_frames > 0u && std::fabs(rstick_x) <= 0.55f) {
            return 0u;
        }
        if (rstick_x < -0.25f) return (1u << 8);
        if (rstick_x > 0.25f) return (1u << 9);
        return 0u;
    }
};

} // namespace zweinx::runtime
