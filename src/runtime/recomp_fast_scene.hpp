#pragma once

#include "runtime/guest_cpu.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace zweinx::runtime {

using SceneRecompFnPtr = void (*)(GuestCtx* __restrict, uint8_t* __restrict, HleDispatcher* __restrict);

inline void mat4_mul_fast(const float* a, const float* b, float* out) noexcept {
#if defined(__aarch64__)
    const float32x4_t b0 = vld1q_f32(b + 0);
    const float32x4_t b1 = vld1q_f32(b + 4);
    const float32x4_t b2 = vld1q_f32(b + 8);
    const float32x4_t b3 = vld1q_f32(b + 12);
    for (int r = 0; r < 4; ++r) {
        const float32x4_t ar = vld1q_f32(a + r * 4);
        float32x4_t acc = vmulq_laneq_f32(b0, ar, 0);
        acc = vfmaq_laneq_f32(acc, b1, ar, 1);
        acc = vfmaq_laneq_f32(acc, b2, ar, 2);
        acc = vfmaq_laneq_f32(acc, b3, ar, 3);
        vst1q_f32(out + r * 4, acc);
    }
#else
    for (int r = 0; r < 4; ++r) {
        const float a0 = a[r * 4 + 0], a1 = a[r * 4 + 1], a2 = a[r * 4 + 2], a3 = a[r * 4 + 3];
        for (int c = 0; c < 4; ++c) {
            out[r * 4 + c] = a0 * b[0 + c] + a1 * b[4 + c] + a2 * b[8 + c] + a3 * b[12 + c];
        }
    }
#endif
}

// Native equivalent of sub_00478850 (extracts 3-axis scale of a 4x4 matrix with translation zeroed).
inline void extract_mat4_scale_inline(const uint8_t* __restrict mem, uint32_t mat_va, float out[4]) noexcept {
    float m[16]{};
    std::memcpy(m, guest_read_ptr(const_cast<uint8_t*>(mem), mat_va, 64u), 64u);
    auto axis_len = [&](float x, float y, float z, float w) -> float {
        const float inv_w = (w != 0.0f) ? (1.0f / w) : 0.0f;
        const float vx = x * inv_w, vy = y * inv_w, vz = z * inv_w;
        return std::sqrt(vx * vx + vy * vy + vz * vz);
    };
    const float m15 = m[15];
    out[0] = axis_len(m[0], m[1], m[2], m[3] + m15);
    out[1] = axis_len(m[4], m[5], m[6], m[7] + m15);
    out[2] = axis_len(m[8], m[9], m[10], m[11] + m15);
    out[3] = 0.0f;
}

inline void fast_sub_00478850(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out_va = mem_r32(mem, ctx->esp + 4u);
    float s[4]{};
    extract_mat4_scale_inline(mem, ctx->ecx, s);
    std::memcpy(guest_write_ptr(mem, out_va, 16u), s, 16u);
    ctx->eax = out_va;
    (void)pop32(ctx, mem);
    ctx->esp += 4u;
}

// Native equivalent of sub_00474ae0 (frustum sphere visibility test against clip-space matrix).
inline uint32_t frustum_sphere_visible_inline(const float center[3], const float m[16], float radius) noexcept {
    const float rx = center[0] * m[0] + center[1] * m[4] + center[2] * m[8] + m[12];
    const float ry = center[0] * m[1] + center[1] * m[5] + center[2] * m[9] + m[13];
    const float rz = center[0] * m[2] + center[1] * m[6] + center[2] * m[10] + m[14];
    const float rw = center[0] * m[3] + center[1] * m[7] + center[2] * m[11] + m[15];

    if (rw > 0.0f) {
        const float zcl = std::fmin(rz, rw);
        const float diff = std::fmax(0.0f, rw - zcl);
        const float lim = (radius + radius) * diff + rw;
        if (rx < -lim || rx > lim || ry < -lim || ry > lim) return 0u;
        return 1u;
    } else {
        const float nrw = -rw;
        const float nrz = -rz;
        const float mx = std::fmax(nrz, nrw);
        const float diff = std::fmin(0.0f, nrw - mx);
        const float lim = radius * diff - rw;
        const float nrx = -rx;
        const float nry = -ry;
        if (nrx < -lim || nrx > lim || nry < -lim || nry > lim) return 0u;
        return 1u;
    }
}

inline void fast_sub_00474ae0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t pos_va = mem_r32(mem, ctx->esp + 4u);
    const uint32_t mat_va = mem_r32(mem, ctx->esp + 8u);
    const float radius = mem_rf32(mem, ctx->esp + 12u);
    float pos[3]{}, m[16]{};
    std::memcpy(pos, guest_read_ptr(mem, pos_va, 12u), 12u);
    std::memcpy(m, guest_read_ptr(mem, mat_va, 64u), 64u);
    const uint32_t vis = frustum_sphere_visible_inline(pos, m, radius);
    ctx->eax = vis;
    if (vis == 0u) set_flags_logic<uint32_t>(ctx, 0u);
    (void)pop32(ctx, mem);
}

// Native equivalent of sub_0053534c (recursive 2D distance-squared spatial entity gather).
inline void fast_sub_0053534c_dispatch(GuestCtx* __restrict ctx, uint8_t* __restrict mem,
                                       HleDispatcher* __restrict hle, SceneRecompFnPtr fn_0044db00) {
    const uint32_t root = ctx->eax;
    const uint32_t out_arr = ctx->edx;
    const int32_t max_cnt = static_cast<int32_t>(ctx->ecx);
    const uint32_t cnt_ptr = mem_r32(mem, ctx->esp + 4u);
    const int32_t max_dist_sq = static_cast<int32_t>(mem_r32(mem, ctx->esp + 8u));
    const float ref_x = mem_rf32(mem, 0x02d8b8fcu);
    const float ref_y = mem_rf32(mem, 0x02d8b900u);

    auto walk = [&](auto&& self, uint32_t node) -> void {
        const int32_t child_cnt = static_cast<int32_t>(mem_r32(mem, node + 0x74cu));
        if (child_cnt <= 0) return;
        for (int32_t i = 0; i < child_cnt; ++i) {
            const uint32_t child = mem_r32(mem, node + 0x1750u + 4u * static_cast<uint32_t>(i));
            if ((mem_r32(mem, child + 0xacu) & 0x80000000u) == 0u) {
                self(self, child);
                if (ctx->halted) return;
            } else {
                const int32_t cur_cnt = static_cast<int32_t>(mem_r32(mem, cnt_ptr));
                if (max_cnt <= cur_cnt) break;
                const float cx = mem_rf32(mem, child + 0x24cu + 0x30u);
                const float cy = mem_rf32(mem, child + 0x24cu + 0x34u);
                const int32_t dx = x86_f64_to_i32_trunc(static_cast<double>(cx - ref_x));
                const int32_t dy = x86_f64_to_i32_trunc(static_cast<double>(cy - ref_y));
                const int32_t dist_sq = static_cast<int32_t>(
                    static_cast<uint32_t>(dx * dx) + static_cast<uint32_t>(dy * dy));
                if (max_dist_sq > dist_sq) {
                    push32(ctx, mem, 0u);
                    push32(ctx, mem, 0u);
                    push32(ctx, mem, 0x10u);
                    ctx->ecx = child;
                    push32(ctx, mem, 0x00535414u);
                    call_recomp(fn_0044db00, ctx, mem, hle);
                    if (ctx->halted) return;
                    const uint32_t cidx = mem_r32(mem, cnt_ptr);
                    mem_w32(mem, out_arr + 4u * cidx, ctx->eax);
                    if (ctx->eax != 0u) {
                        mem_w32(mem, cnt_ptr, cidx + 1u);
                    }
                }
            }
        }
    };

    walk(walk, root);
    if (ctx->halted) return;
    (void)pop32(ctx, mem);
}

// Native scene-graph render walker for sub_00452210 (eliminates 1,224 x 1.2 KiB guest stack frames/frame).
// Rare debug/fog/rim-light branches delegate cleanly to sub_00452210_leaf for 100% behavioral parity.
inline void fast_sub_00452210_dispatch(GuestCtx* __restrict ctx, uint8_t* __restrict mem,
                                       HleDispatcher* __restrict hle,
                                       SceneRecompFnPtr leaf_fn,
                                       SceneRecompFnPtr fn_00493e00,
                                       SceneRecompFnPtr fn_004ab6d0,
                                       SceneRecompFnPtr fn_004a70d0,
                                       SceneRecompFnPtr fn_00494ca0,
                                       SceneRecompFnPtr fn_004a92a0,
                                       SceneRecompFnPtr fn_004535fc) {
    const uint32_t orig_esp = ctx->esp;
    const uint32_t root = ctx->ecx;
    uint32_t args[6];
    std::memcpy(args, guest_read_ptr(mem, orig_esp + 4u, sizeof(args)), sizeof(args));

    const uint32_t mvp_va = args[1];
    const uint32_t light_va = args[2];
    const uint32_t mask = args[3];

    float init_col[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float init_emi[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    if (args[4] != 0u) std::memcpy(init_col, guest_read_ptr(mem, args[4], 16u), 16u);
    if (args[5] != 0u) std::memcpy(init_emi, guest_read_ptr(mem, args[5], 16u), 16u);

    // Scratch space on guest stack for passing color/emissive Vec4 pointers to callees.
    ctx->esp -= 64u;
    const uint32_t scratch_va = ctx->esp;

    float mvp[16]{};
    std::memcpy(mvp, guest_read_ptr(mem, mvp_va, 64u), 64u);

    const bool dbg_bone = (mem_r32(mem, 0x02d13ee8u) != 0u);
    const bool dbg_bbox = (mem_r32(mem, 0x02d8b750u) != 0u);
    const bool shadow_pass = (mem_r32(mem, 0x02d8b760u) != 0u);
    const bool filter_2d13f28 = (mem_r32(mem, 0x02d13f28u) != 0u);
    const bool draw_extra = (mem_r32(mem, 0x02d13ee4u) != 0u);

    const double thr_lo = mem_rf64(mem, 0x0059bc38u);
    const double thr_hi = mem_rf64(mem, 0x0059bc40u);
    const double rad_lim = mem_rf64(mem, 0x0059bc48u);
    const double z_lim = mem_rf64(mem, 0x0059bc60u);
    const float alpha_one_ref = mem_rf32(mem, 0x0059c0b0u);
    const float rad_scale = mem_rf32(mem, 0x0059c0b8u);
    const float fade_top = mem_rf32(mem, 0x0059c0bcu);
    const float fade_div = mem_rf32(mem, 0x0059c0a8u);

    auto invoke_leaf = [&](uint32_t node, uint32_t parent_mat_va, const float col[4], const float emi[4]) -> uint32_t {
        const uint32_t saved_esp = ctx->esp;
        ctx->esp -= 32u;
        const uint32_t c_va = ctx->esp;
        const uint32_t e_va = ctx->esp + 16u;
        std::memcpy(guest_write_ptr(mem, c_va, 16u), col, 16u);
        std::memcpy(guest_write_ptr(mem, e_va, 16u), emi, 16u);
        const uint32_t cargs[6] = {parent_mat_va, mvp_va, light_va, mask, c_va, e_va};
        ctx->esp -= 24u;
        std::memcpy(guest_write_ptr(mem, ctx->esp, 24u), cargs, 24u);
        push32(ctx, mem, 0x00453578u);
        ctx->ecx = node;
        leaf_fn(ctx, mem, hle);
        ctx->esp = saved_esp;
        return ctx->eax;
    };

    auto call_4a70d0 = [&](uint32_t p0, uint32_t p1, uint32_t p2) {
        push32(ctx, mem, p2);
        push32(ctx, mem, p1);
        push32(ctx, mem, p0);
        push32(ctx, mem, 0x00452fd2u);
        call_recomp(fn_004a70d0, ctx, mem, hle);
        ctx->esp += 12u;
    };

    auto call_4535fc = [&](uint32_t node, const float out_col[4], const float out_emi[4], uint32_t sort_val) {
        const uint32_t c_va = scratch_va;
        const uint32_t e_va = scratch_va + 16u;
        std::memcpy(guest_write_ptr(mem, c_va, 16u), out_col, 16u);
        std::memcpy(guest_write_ptr(mem, e_va, 16u), out_emi, 16u);
        push32(ctx, mem, sort_val);
        push32(ctx, mem, e_va);
        push32(ctx, mem, c_va);
        push32(ctx, mem, ctx->esp);
        push32(ctx, mem, ctx->esp);
        push32(ctx, mem, ctx->esp);
        ctx->eax = node;
        ctx->ecx = 0u;
        ctx->edx = 0u;
        push32(ctx, mem, 0x00452e89u);
        call_recomp(fn_004535fc, ctx, mem, hle);
        ctx->esp += 24u;
    };

    auto walk = [&](auto&& self, uint32_t node, uint32_t parent_mat_va,
                    const float in_col[4], const float in_emi[4]) -> uint32_t {
        if (mem_r8(mem, node + 0x189au) != 0x1eu) return 0u;
        const uint32_t flags = mem_r32(mem, node + 0xacu);
        if ((flags & 0x20000u) != 0u && shadow_pass) return 0u;

        // Rare root fog-parameter node or debug overlay: delegate entire node to exact lifted leaf.
        if (dbg_bone || dbg_bbox ||
            (mem_r32(mem, node + 0x748u) == 0u && mem_r8(mem, node) == 0x66u)) {
            return invoke_leaf(node, parent_mat_va, in_col, in_emi);
        }

        if ((flags & 0x8000u) != 0u) return 0u;

        float col[4] = {in_col[0], in_col[1], in_col[2], in_col[3]};
        float emi[4] = {in_emi[0], in_emi[1], in_emi[2], in_emi[3]};

        const uint32_t anim = mem_r32(mem, node + 0x2a8u);
        if (anim != 0u) {
            if (mem_r32(mem, anim + 0x70u) != 0u) {
                col[0] = col[1] = col[2] = col[3] = 1.0f;
            }
            if (mem_r32(mem, anim + 0x78u) != 0u) {
                const uint32_t s = mem_r32(mem, node + 0xa0u);
                if (static_cast<uint32_t>(s - 0x1fu) < 0x20u &&
                    ((1u << ((s + 1u) & 31u)) & 0x20300001u) != 0u) {
                    emi[0] = emi[1] = emi[2] = emi[3] = 0.0f;
                }
            }
        }

        const float node_alpha = mem_rf32(mem, node + 0x2b8u);
        const bool can_draw =
            (flags == 0u || (mask & flags) != 0u) &&
            (!filter_2d13f28 || (flags & 0x1000000u) != 0u) &&
            (static_cast<double>(col[3]) * static_cast<double>(node_alpha) > 0.0) &&
            (mem_r8(mem, node + 0x700u) == 0u) &&
            ((flags & 0x0e20u) == 0u) &&
            (mem_r32(mem, node + 0xa4u) != 0u);

        if (can_draw) {
            float sc[4]{};
            extract_mat4_scale_inline(mem, node + 0x24cu, sc);
            const uint32_t mesh_ptr = mem_r32(mem, node + 0x9cu);
            if (sc[0] > 0.0f && sc[1] > 0.0f && sc[2] > 0.0f &&
                mesh_ptr != 0u && mem_r32(mem, node + 0xa8u) != 0u && mem_r32(mem, node + 0x64u) != 0u) {

                const float wx = mem_rf32(mem, node + 0x24cu + 0x30u);
                const float wy = mem_rf32(mem, node + 0x24cu + 0x34u);
                const float wz = mem_rf32(mem, node + 0x24cu + 0x38u);
                const float bcenter[3] = {
                    wx + mem_rf32(mem, node + 0x6d0u),
                    wy + mem_rf32(mem, node + 0x6d4u),
                    wz + mem_rf32(mem, node + 0x6d8u),
                };
                const float node_b0 = mem_rf32(mem, node + 0xb0u);
                bool visible = true;
                if ((flags & 0x40u) == 0u) {
                    visible = (frustum_sphere_visible_inline(bcenter, mvp, node_b0) != 0u);
                }

                if (visible) {
                    float node_col[4]{}, node_emi[4]{};
                    std::memcpy(node_col, guest_read_ptr(mem, node + 0x2acu, 16u), 16u);
                    std::memcpy(node_emi, guest_read_ptr(mem, node + 0x2bcu, 16u), 16u);
                    const float node_rad = mem_rf32(mem, node + 0x6dcu);

                    // Optional distance-fade transparent pass (L_00452bbd).
                    const double db0 = static_cast<double>(node_b0);
                    if (db0 >= thr_lo && db0 <= thr_hi) {
                        bool pass_vis = true;
                        if (static_cast<double>(node_rad) <= rad_lim) {
                            pass_vis = (frustum_sphere_visible_inline(bcenter, mvp, node_rad * rad_scale) != 0u);
                        }
                        if (pass_vis) {
                            const float fade_a = (fade_top - node_b0) / fade_div;
                            const float fcol[4] = {
                                col[0] * node_col[0],
                                col[1] * node_col[1],
                                col[2] * node_col[2],
                                col[3] * node_col[3] * fade_a,
                            };
                            const float femi[4] = {
                                emi[0] + node_emi[0],
                                emi[1] + node_emi[1],
                                emi[2] + node_emi[2],
                                emi[3] + node_emi[3],
                            };
                            call_4535fc(node, fcol, femi, 4u);
                            if (ctx->halted) return 0u;
                        }
                    }

                    // Transparent vs opaque dispatch (L_00452d46).
                    const bool is_opaque_path =
                        ((flags & 0x2u) == 0u) &&
                        ((node_alpha == alpha_one_ref) || (anim != 0u && mem_r32(mem, anim + 0x70u) != 0u));

                    if (!is_opaque_path) {
                        bool tvis = true;
                        if (static_cast<double>(node_rad) <= rad_lim) {
                            tvis = (frustum_sphere_visible_inline(bcenter, mvp, node_rad * rad_scale) != 0u);
                        }
                        if (tvis) {
                            const float tcol[4] = {
                                col[0] * node_col[0],
                                col[1] * node_col[1],
                                col[2] * node_col[2],
                                col[3] * node_col[3],
                            };
                            const float temi[4] = {
                                emi[0] + node_emi[0],
                                emi[1] + node_emi[1],
                                emi[2] + node_emi[2],
                                emi[3] + node_emi[3],
                            };
                            const int32_t b4 = static_cast<int32_t>(mem_r32(mem, node + 0xb4u));
                            call_4535fc(node, tcol, temi, (b4 > 1) ? 0u : static_cast<uint32_t>(b4));
                            if (ctx->halted) return 0u;
                        }
                    } else if ((flags & 0x8u) != 0u) {
                        // Rare custom rim-light path: delegate this node to lifted leaf and return directly.
                        return invoke_leaf(node, parent_mat_va, in_col, in_emi);
                    } else {
                        // Hot opaque render path (L_00452efc).
                        const uint32_t skin = mem_r32(mem, node + 0x704u);
                        if (skin != 0u) {
                            const uint32_t bone_cnt = mem_r32(mem, skin + 0xa818u);
                            if (bone_cnt != 0u) {
                                push32(ctx, mem, mvp_va);
                                push32(ctx, mem, node + 0x24cu);
                                push32(ctx, mem, bone_cnt);
                                push32(ctx, mem, skin + 0x8818u);
                                ctx->ecx = mesh_ptr;
                                push32(ctx, mem, 0x00452f49u);
                                call_recomp(fn_00493e00, ctx, mem, hle);
                                if (ctx->halted) return 0u;
                            }
                        }

                        if (mem_r32(mem, node + 0x1c0u) != 0u) {
                            int32_t frm = static_cast<int32_t>(mem_r32(mem, node + 0x2ccu));
                            const int32_t max_frm = static_cast<int32_t>(mem_r32(mem, node + 0x1c8u));
                            if (frm >= max_frm) frm = max_frm - 1;
                            const uint32_t step = mem_r32(mem, node + 0x1c4u);
                            const uint32_t s0 = static_cast<uint32_t>(frm * static_cast<int32_t>(step));
                            push32(ctx, mem, s0 + step);
                            push32(ctx, mem, s0);
                            ctx->ecx = mesh_ptr;
                            push32(ctx, mem, 0x00452fadu);
                            call_recomp(fn_004ab6d0, ctx, mem, hle);
                            if (ctx->halted) return 0u;
                        } else {
                            push32(ctx, mem, 0x1000u);
                            push32(ctx, mem, 0u);
                            ctx->ecx = mesh_ptr;
                            push32(ctx, mem, 0x00452fc7u);
                            call_recomp(fn_004ab6d0, ctx, mem, hle);
                            if (ctx->halted) return 0u;
                        }

                        call_4a70d0(2u, 0u, 0u);
                        if (ctx->halted) return 0u;

                        if (((node_b0 < 0.0f) || (db0 >= z_lim)) && ((flags & 0x40u) != 0u)) {
                            mem_w32(mem, 0x02d8b878u, static_cast<uint32_t>(x86_f64_to_i32_trunc(db0)));
                        } else {
                            mem_w32(mem, 0x02d8b878u, 0u);
                        }

                        if ((flags & 0x800000u) != 0u) {
                            call_4a70d0(9u, 0u, 0u);
                            if (ctx->halted) return 0u;
                        }

                        const float ocol[4] = {
                            col[0] * node_col[0],
                            col[1] * node_col[1],
                            col[2] * node_col[2],
                            col[3] * node_col[3],
                        };
                        const float oemi[4] = {
                            emi[0] + node_emi[0],
                            emi[1] + node_emi[1],
                            emi[2] + node_emi[2],
                            emi[3] + node_emi[3],
                        };
                        const uint32_t c_va = scratch_va;
                        const uint32_t e_va = scratch_va + 16u;
                        std::memcpy(guest_write_ptr(mem, c_va, 16u), ocol, 16u);
                        std::memcpy(guest_write_ptr(mem, e_va, 16u), oemi, 16u);
                        push32(ctx, mem, e_va);
                        push32(ctx, mem, c_va);
                        push32(ctx, mem, light_va);
                        push32(ctx, mem, mem_r32(mem, node + 0xa0u));
                        push32(ctx, mem, mvp_va);
                        push32(ctx, mem, node + 0x24cu);
                        ctx->ecx = mesh_ptr;
                        push32(ctx, mem, 0x00453381u);
                        call_recomp(fn_00494ca0, ctx, mem, hle);
                        if (ctx->halted) return 0u;

                        if ((flags & 0x800000u) != 0u) {
                            call_4a70d0(9u, 1u, 0u);
                            if (ctx->halted) return 0u;
                        }

                        mem_w32(mem, 0x02d8b878u, 0u);
                        if (draw_extra) {
                            push32(ctx, mem, node + 0x6e0u);
                            push32(ctx, mem, mvp_va);
                            push32(ctx, mem, node + 0x24cu);
                            ctx->ecx = mesh_ptr;
                            push32(ctx, mem, 0x004533d6u);
                            call_recomp(fn_004a92a0, ctx, mem, hle);
                            if (ctx->halted) return 0u;
                        }
                    }
                }
            }
        }

        // Child traversal (L_004533db).
        const uint8_t single_child = mem_r8(mem, node + 0x1854u);
        if (single_child != 0u) {
            if ((flags & 0x20u) == 0u) {
                const uint32_t child = mem_r32(mem, node + 0x174cu + 4u * static_cast<uint32_t>(single_child));
                self(self, child, node + 0x24cu, col, emi);
                if (ctx->halted) return 0u;
            }
            return 1u;
        }

        float child_col[4] = {col[0], col[1], col[2], col[3]};
        float child_emi[4] = {emi[0], emi[1], emi[2], emi[3]};
        if (anim != 0u) {
            if (mem_r32(mem, anim + 0x70u) != 0u && mem_r32(mem, anim + 0x74u) != 0u) {
                float nc[4]{};
                std::memcpy(nc, guest_read_ptr(mem, node + 0x2acu, 16u), 16u);
                for (int k = 0; k < 4; ++k) child_col[k] *= nc[k];
            }
            if (mem_r32(mem, anim + 0x78u) != 0u && mem_r32(mem, anim + 0x7cu) != 0u) {
                float ne[4]{};
                std::memcpy(ne, guest_read_ptr(mem, node + 0x2bcu, 16u), 16u);
                for (int k = 0; k < 4; ++k) child_emi[k] += ne[k];
            }
        }

        const int32_t child_cnt = static_cast<int32_t>(mem_r32(mem, node + 0x74cu));
        for (int32_t i = 0; i < child_cnt; ++i) {
            const uint32_t child = mem_r32(mem, node + 0x1750u + 4u * static_cast<uint32_t>(i));
            self(self, child, node + 0x24cu, child_col, child_emi);
            if (ctx->halted) return 0u;
        }

        const uint32_t post_cb = mem_r32(mem, node + 0x74u);
        if (post_cb != 0u) {
            const uint32_t saved_esp = ctx->esp;
            ctx->esp -= 32u;
            const uint32_t cc_va = ctx->esp;
            const uint32_t ce_va = ctx->esp + 16u;
            std::memcpy(guest_write_ptr(mem, cc_va, 16u), child_col, 16u);
            std::memcpy(guest_write_ptr(mem, ce_va, 16u), child_emi, 16u);
            push32(ctx, mem, ce_va);
            push32(ctx, mem, cc_va);
            push32(ctx, mem, mask);
            push32(ctx, mem, light_va);
            push32(ctx, mem, mvp_va);
            push32(ctx, mem, node + 0x24cu);
            push32(ctx, mem, 0x004535b5u);
            hle->dispatch_indirect(*ctx, post_cb);
            if (ctx->halted) return 0u;
            ctx->esp = saved_esp;
        }

        return 1u;
    };

    const uint32_t ret = walk(walk, root, args[0], init_col, init_emi);
    if (ctx->halted) return;
    ctx->eax = ret;
    if (ret == 0u) set_flags_logic<uint32_t>(ctx, 0u);
    ctx->esp = orig_esp + 28u;
}

} // namespace zweinx::runtime
