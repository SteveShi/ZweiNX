#pragma once

#include "runtime/guest_cpu.hpp"
#include "runtime/recomp_fast_scene.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace zweinx::runtime {

using RecompFnPtr = void (*)(GuestCtx* __restrict, uint8_t* __restrict, HleDispatcher* __restrict);
using Sub45a600LeafFn = RecompFnPtr;

inline void read_mat_translation(const uint8_t* mem, uint32_t mat_va, float out[3]) {
    if (mat_va != 0u && guest_in_bounds(mat_va + 0x30u, 12u)) {
        std::memcpy(out, guest_read_ptr(mem, mat_va + 0x30u, 12u), 12u);
        if (out[0] == 0.0f) out[0] = 0.0f;
        if (out[1] == 0.0f) out[1] = 0.0f;
        if (out[2] == 0.0f) out[2] = 0.0f;
    } else {
        out[0] = out[1] = out[2] = 0.0f;
    }
}

inline void mul_mat4_row3(const float a_row3[4], const float b[16], float out[3]) {
    out[0] = a_row3[0] * b[0] + a_row3[1] * b[4] + a_row3[2] * b[8] + a_row3[3] * b[12];
    out[1] = a_row3[0] * b[1] + a_row3[1] * b[5] + a_row3[2] * b[9] + a_row3[3] * b[13];
    out[2] = a_row3[0] * b[2] + a_row3[1] * b[6] + a_row3[2] * b[10] + a_row3[3] * b[14];
    if (out[0] == 0.0f) out[0] = 0.0f;
    if (out[1] == 0.0f) out[1] = 0.0f;
    if (out[2] == 0.0f) out[2] = 0.0f;
}

inline void mul_mat4(const float a[16], const float b[16], float out[16]) {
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
            out[r * 4 + c] = a0 * b[0 * 4 + c] + a1 * b[1 * 4 + c] + a2 * b[2 * 4 + c] + a3 * b[3 * 4 + c];
        }
    }
#endif
}

inline void transform_vec3_mat4(const float v[3], const float m[16], float out[3]) {
#if defined(__aarch64__)
    float32x4_t acc = vmulq_n_f32(vld1q_f32(m + 0), v[0]);
    acc = vfmaq_n_f32(acc, vld1q_f32(m + 4), v[1]);
    acc = vfmaq_n_f32(acc, vld1q_f32(m + 8), v[2]);
    acc = vaddq_f32(acc, vld1q_f32(m + 12));
    float r[4];
    vst1q_f32(r, acc);
#else
    float r[4];
    for (int i = 0; i < 4; ++i) {
        r[i] = v[0] * m[i] + v[1] * m[4 + i] + v[2] * m[8 + i] + m[12 + i];
    }
#endif
    const float w = r[3];
    out[0] = r[0] / w;
    out[1] = r[1] / w;
    out[2] = r[2] / w;
}

// Bit-exact native tree/flag/distance walker for sub_0045a600.
// leaf_fn returns -3 (0xfffffffd) at L_0045b313 so node_b children recurse natively without guest stack frames.
inline void fast_sub_0045a600_dispatch(GuestCtx* __restrict ctx, uint8_t* __restrict mem,
                                       HleDispatcher* __restrict hle, Sub45a600LeafFn leaf_fn) {
    const uint32_t orig_esp = ctx->esp;
    const uint32_t root_a = ctx->ecx;
    uint32_t args[14];
    std::memcpy(args, guest_read_ptr(mem, orig_esp + 4u, sizeof(args)), sizeof(args));

    const uint32_t mat_a_va = args[0];
    const uint32_t root_b = args[1];
    const uint32_t off_arr_va = args[3];
    const uint32_t out_count_ptr = args[5];
    const uint32_t mode = args[9];
    const uint32_t exclude_mask = args[13];
    const double max_pair_dist2 = mem_rf64(mem, 0x0059bdd8u);

    auto walk = [&](auto&& self, uint32_t node_a, uint32_t node_b) -> int32_t {
        if (mem_r32(mem, 0x02d13f38u) == 0u) {
            if (mem_r8(mem, node_a + 0x700u) != 0u || mem_r8(mem, node_b + 0x700u) != 0u) {
                return static_cast<int32_t>(mem_r32(mem, out_count_ptr));
            }
        }

        const uint32_t flags_a = mem_r32(mem, node_a + 0xacu);
        if ((flags_a & 0x400u) == 0u) {
            const int32_t cnt_a = static_cast<int32_t>(mem_r32(mem, node_a + 0x74cu));
            for (int32_t i = 0; i < cnt_a; ++i) {
                const uint32_t child_a = mem_r32(mem, node_a + 0x1750u + 4u * static_cast<uint32_t>(i));
                const int32_t r = self(self, child_a, node_b);
                if (ctx->halted) return 0;
                if (r < 0) return r;
            }
            return static_cast<int32_t>(mem_r32(mem, out_count_ptr));
        }

        const uint32_t flags_b = mem_r32(mem, node_b + 0xacu);
        bool can_test = ((flags_b & 0x0e04u) != 0u);
        if (can_test && exclude_mask != 0u && (flags_b & exclude_mask) != 0u) {
            can_test = false;
        }
        if (can_test && mode == 4u) {
            const uint32_t is_4m = flags_b & 0x04000000u;
            if (is_4m == 0u) {
                if ((mem_r32(mem, node_b + 0xb4u) != 0u || (flags_b & 0x200u) == 0u) &&
                    (flags_b & 0x800u) == 0u) {
                    can_test = false;
                } else if ((flags_b & 0x400u) != 0u) {
                    can_test = false;
                }
            }
        }
        if (can_test) {
            const uint32_t m_a = mem_r8(mem, node_a + 0x1899u);
            const uint32_t m_b = mem_r8(mem, node_b + 0x1899u);
            if (((m_a & (m_b >> 4)) == 0u) || ((m_b & (m_a >> 4)) == 0u)) {
                can_test = false;
            }
        }

        // Fast native pair-distance rejection matching L_0045a868..L_0045ad7e when node_b is sphere/capsule (!0x200 && (0x400|0x800)).
        if (can_test && (flags_b & 0x200u) == 0u && (flags_b & 0x0c00u) != 0u) {
            const uint32_t cnt = mem_r32(mem, out_count_ptr);
            const uint32_t off_va = off_arr_va + (cnt << 4);
            if (guest_in_bounds(off_va, 12u)) {
                float off[3];
                std::memcpy(off, guest_ptr(mem, off_va), 12u);
                float pos_a[3];
                bool have_pos_a = false;
                const uint32_t parent_a = mem_r32(mem, node_a + 0x748u);
                if (parent_a != 0u && mem_r8(mem, parent_a + 0x700u) != 0u) {
                    read_mat_translation(mem, node_a + 0x24cu, pos_a);
                    pos_a[0] += off[0];
                    pos_a[1] += off[1];
                    pos_a[2] += off[2];
                    have_pos_a = true;
                } else if (mat_a_va != 0u && guest_in_bounds(mat_a_va, 64u)) {
                    const uint32_t bone_arr = mem_r32(mem, node_a + 0x290u);
                    const uint32_t mat2_va = (bone_arr != 0u)
                                                 ? (bone_arr + (mem_r32(mem, node_a + 0x2ccu) << 6))
                                                 : (node_a + 0x1ccu);
                    if (guest_in_bounds(mat2_va + 0x30u, 16u)) {
                        float m[16], a_row3[4];
                        std::memcpy(m, guest_ptr(mem, mat_a_va), 64u);
                        m[12] += off[0];
                        m[13] += off[1];
                        m[14] += off[2];
                        std::memcpy(a_row3, guest_ptr(mem, mat2_va + 0x30u), 16u);
                        mul_mat4_row3(a_row3, m, pos_a);
                        mem_w32(mem, 0x02d13f60u, mem_r32(mem, 0x02d13f60u) + 1u);
                        have_pos_a = true;
                    }
                }
                if (have_pos_a) {
                    float pos_b[3];
                    read_mat_translation(mem, node_b + 0x24cu, pos_b);
                    const float dx = pos_b[0] - pos_a[0];
                    const float dy = pos_b[1] - pos_a[1];
                    const float dz = pos_b[2] - pos_a[2];
                    if (static_cast<double>(dx * dx + dy * dy + dz * dz) > max_pair_dist2) {
                        can_test = false;
                    }
                }
            }
        }

        if (!can_test) {
            const int32_t cnt_b = static_cast<int32_t>(mem_r32(mem, node_b + 0x74cu));
            for (int32_t j = 0; j < cnt_b; ++j) {
                const uint32_t child_b = mem_r32(mem, node_b + 0x1750u + 4u * static_cast<uint32_t>(j));
                const int32_t r = self(self, node_a, child_b);
                if (ctx->halted) return 0;
                if (r < 0) return r;
            }
            return static_cast<int32_t>(mem_r32(mem, out_count_ptr));
        }

        uint32_t call_args[14];
        std::memcpy(call_args, args, sizeof(call_args));
        call_args[1] = node_b;
        ctx->esp -= 56u;
        std::memcpy(guest_write_ptr(mem, ctx->esp, sizeof(call_args)), call_args, sizeof(call_args));
        push32(ctx, mem, 0x0045b377u);
        ctx->ecx = node_a;
        leaf_fn(ctx, mem, hle);
        if (ctx->halted) return 0;
        const int32_t lr = static_cast<int32_t>(ctx->eax);
        if (lr == -3) {
            const int32_t cnt_b = static_cast<int32_t>(mem_r32(mem, node_b + 0x74cu));
            for (int32_t j = 0; j < cnt_b; ++j) {
                const uint32_t child_b = mem_r32(mem, node_b + 0x1750u + 4u * static_cast<uint32_t>(j));
                const int32_t r = self(self, node_a, child_b);
                if (ctx->halted) return 0;
                if (r < 0) return r;
            }
            return static_cast<int32_t>(mem_r32(mem, out_count_ptr));
        }
        return lr;
    };

    const int32_t res = walk(walk, root_a, root_b);
    if (ctx->halted) return;
    ctx->eax = static_cast<uint32_t>(res);
    ctx->esp = orig_esp + 60u;
}

// Bit-exact clip-space frustum sphere test matching sub_00474ae0.
inline bool fast_frustum_test_00474ae0(const uint8_t* mem, const float center[3], uint32_t vp_va, float radius) {
    if (vp_va == 0u || !guest_in_bounds(vp_va, 64u)) return true;
    float m[16];
    std::memcpy(m, guest_read_ptr(mem, vp_va, 64u), 64u);
    float clip[4];
#if defined(__aarch64__)
    float32x4_t acc = vmulq_n_f32(vld1q_f32(m + 0), center[0]);
    acc = vfmaq_n_f32(acc, vld1q_f32(m + 4), center[1]);
    acc = vfmaq_n_f32(acc, vld1q_f32(m + 8), center[2]);
    acc = vaddq_f32(acc, vld1q_f32(m + 12));
    vst1q_f32(clip, acc);
#else
    for (int i = 0; i < 4; ++i) {
        clip[i] = center[0] * m[i] + center[1] * m[4 + i] + center[2] * m[8 + i] + m[12 + i];
    }
#endif
    if (clip[3] > 0.0f) {
        const float min_zw = std::fmin(clip[2], clip[3]);
        const float t = (radius + radius) * std::fmax(0.0f, clip[3] - min_zw) + clip[3];
        const float neg_t = -t;
        if (neg_t > clip[0] || clip[0] > t || neg_t > clip[1] || !(clip[1] <= t)) return false;
        return true;
    } else {
        const float max_n = std::fmax(-clip[2], -clip[3]);
        const float t = radius * std::fmin(0.0f, (-clip[3]) - max_n) - clip[3];
        const float neg_t = -t;
        const float nx = -clip[0];
        const float ny = -clip[1];
        if (neg_t > nx || nx > t || neg_t > ny || !(ny <= t)) return false;
        return true;
    }
}

// Bit-exact native tree/flag/frustum walker for sub_00456bb0 (shadow/depth scene-graph traversal).
inline void fast_sub_00456bb0_dispatch(GuestCtx* __restrict ctx, uint8_t* __restrict mem,
                                       HleDispatcher* __restrict hle,
                                       RecompFnPtr fn_493e00, RecompFnPtr fn_4aa160) {
    const uint32_t orig_esp = ctx->esp;
    const uint32_t root = ctx->ecx;
    uint32_t args[17];
    std::memcpy(args, guest_read_ptr(mem, orig_esp + 4u, sizeof(args)), sizeof(args));

    const bool global_skip_cull =
        (mem_r32(mem, 0x03626134u) != 0u && static_cast<int32_t>(mem_r32(mem, 0x005d8048u)) >= 2);
    const uint32_t vp_va = args[1];

    uint32_t draw_args[16];
    draw_args[1] = args[1];
    draw_args[2] = args[3];
    draw_args[3] = args[2];
    for (int i = 4; i <= 14; ++i) draw_args[i] = args[i];
    draw_args[15] = args[16];

    auto walk = [&](auto&& self, uint32_t node) -> uint32_t {
        const uint32_t flags = mem_r32(mem, node + 0xacu);
        if ((flags & 0x8000u) != 0u) return 0u;

        const uint32_t mesh = mem_r32(mem, node + 0x9cu);
        if (mesh != 0u && (flags & 0x10u) != 0u && (flags & 0x0e00u) == 0u &&
            mem_r32(mem, node + 0xa8u) != 0u) {
            bool visible = true;
            if (!global_skip_cull && (flags & 0x40u) == 0u) {
                float local_c[3], trans[3];
                std::memcpy(local_c, guest_read_ptr(mem, node + 0x6d0u, 12u), 12u);
                read_mat_translation(mem, node + 0x24cu, trans);
                const float world_c[3] = {local_c[0] + trans[0], local_c[1] + trans[1], local_c[2] + trans[2]};
                visible = fast_frustum_test_00474ae0(mem, world_c, vp_va, mem_rf32(mem, node + 0xb0u));
            }
            if (visible) {
                // Inline sub_004ab6d0(mesh, 0, 0x400)
                mem_w32(mem, mesh + 0x48u, 0u);
                mem_w32(mem, mesh + 0x4cu, 0x400u);

                const uint32_t skel = mem_r32(mem, node + 0x704u);
                if (skel != 0u) {
                    const uint32_t bone_cnt = mem_r32(mem, skel + 0xa818u);
                    if (bone_cnt != 0u) {
                        const uint32_t sargs[4] = {skel + 0x8818u, bone_cnt, node + 0x24cu, vp_va};
                        ctx->esp -= 16u;
                        std::memcpy(guest_write_ptr(mem, ctx->esp, 16u), sargs, 16u);
                        push32(ctx, mem, 0x00456cc8u);
                        ctx->ecx = mesh;
                        fn_493e00(ctx, mem, hle);
                        if (ctx->halted) return 0u;
                    }
                }

                const uint32_t saved_5d89c8 = mem_r32(mem, 0x005d89c8u);
                if ((flags & 0x08000000u) != 0u) {
                    mem_wf32(mem, 0x005d89c8u, mem_rf32(mem, 0x005d89c8u) - mem_rf32(mem, 0x0059c170u));
                }

                draw_args[0] = node + 0x24cu;
                ctx->esp -= 64u;
                std::memcpy(guest_write_ptr(mem, ctx->esp, 64u), draw_args, 64u);
                push32(ctx, mem, 0x00456da7u);
                ctx->ecx = mem_r32(mem, node + 0x9cu);
                fn_4aa160(ctx, mem, hle);
                if (ctx->halted) return 0u;

                mem_w32(mem, 0x005d89c8u, saved_5d89c8);
            }
        }

        const int32_t child_cnt = static_cast<int32_t>(mem_r32(mem, node + 0x74cu));
        for (int32_t i = 0; i < child_cnt; ++i) {
            const uint32_t child = mem_r32(mem, node + 0x1750u + 4u * static_cast<uint32_t>(i));
            self(self, child);
            if (ctx->halted) return 0u;
        }

        const uint32_t cb = mem_r32(mem, node + 0x78u);
        if (cb != 0u) {
            uint32_t cb_args[17];
            cb_args[0] = node + 0x24cu;
            std::memcpy(cb_args + 1, args + 1, 16u * sizeof(uint32_t));
            ctx->esp -= 68u;
            std::memcpy(guest_write_ptr(mem, ctx->esp, sizeof(cb_args)), cb_args, sizeof(cb_args));
            push32(ctx, mem, 0x00456f5fu);
            hle->dispatch_indirect(*ctx, cb);
            if (ctx->halted) return 0u;
            ctx->esp += 68u;
        }
        return 1u;
    };

    const uint32_t res = walk(walk, root);
    if (ctx->halted) return;
    ctx->eax = res;
    ctx->esp = orig_esp + 72u;
}

// Conservative NEON 4-wide sphere-skip core (exact double fallback near boundary).
inline uint32_t skip_spheres_offset_neon(const uint8_t*& sp, int32_t& j, int32_t& k, int32_t tri_cnt,
                                         const float off[3], const float q[3], double q_rad) {
    uint32_t skipped = 0u;
#if defined(__aarch64__)
    const float ox = off[0] - q[0];
    const float oy = off[1] - q[1];
    const float oz = off[2] - q[2];
    const float q_rad_f = static_cast<float>(q_rad);
    const float32x4_t vox = vdupq_n_f32(ox);
    const float32x4_t voy = vdupq_n_f32(oy);
    const float32x4_t voz = vdupq_n_f32(oz);
    const float32x4_t vqr = vdupq_n_f32(q_rad_f);
    const float32x4_t vscale = vdupq_n_f32(1.002f);
    const float32x4_t veps = vdupq_n_f32(1.0e-2f);

    while (j + 9 < tri_cnt) {
        const float32x4x4_t s4 = vld4q_f32(reinterpret_cast<const float*>(sp));
        const float32x4_t dx = vaddq_f32(s4.val[0], vox);
        const float32x4_t dy = vaddq_f32(s4.val[1], voy);
        const float32x4_t dz = vaddq_f32(s4.val[2], voz);
        const float32x4_t d2 = vfmaq_f32(vfmaq_f32(vmulq_f32(dx, dx), dy, dy), dz, dz);
        const float32x4_t sum = vaddq_f32(vabsq_f32(vaddq_f32(s4.val[3], vqr)), veps);
        const float32x4_t sum_safe = vmulq_f32(sum, vscale);
        const uint32x4_t mask = vcgtq_f32(d2, vmulq_f32(sum_safe, sum_safe));
        if (vminvq_u32(mask) != 0xffffffffu) {
            break;
        }
        skipped += 4u;
        j += 12;
        k += 4;
        sp += 64;
    }
#endif
    while (j < tri_cnt) {
        float s[4];
        std::memcpy(s, sp, 16u);
        const float dx = (s[0] + off[0]) - q[0];
        const float dy = (s[1] + off[1]) - q[1];
        const float dz = (s[2] + off[2]) - q[2];
        const double d_dist = static_cast<double>(dx * dx + dy * dy + dz * dz);
        const double sum = static_cast<double>(s[3]) + q_rad;
        if (!(d_dist > sum * sum)) {
            break;
        }
        ++skipped;
        j += 3;
        ++k;
        sp += 16;
    }
    return skipped;
}

// Bit-exact point-in-triangle matching sub_00470b00(this=q, v0, v1, v2).
inline bool fast_point_in_tri_00470b00(const float q[3], const float v0[3], const float v1[3], const float v2[3]) {
    const float e1x = v1[0] - v0[0], e1y = v1[1] - v0[1], e1z = v1[2] - v0[2];
    const float e2x = v2[0] - v0[0], e2y = v2[1] - v0[1], e2z = v2[2] - v0[2];
    const float px = q[0] - v0[0], py = q[1] - v0[1], pz = q[2] - v0[2];
    const float d1 = px * e1x + py * e1y + pz * e1z;
    const float d2 = px * e2x + py * e2y + pz * e2z;
    const float e12 = e1x * e2x + e1y * e2y + e1z * e2z;
    const float e22 = e2x * e2x + e2y * e2y + e2z * e2z;
    const float u_num = d1 * e22 - d2 * e12;
    if (!(u_num > 0.0f)) return false;
    const float e11 = e1x * e1x + e1y * e1y + e1z * e1z;
    const float v_num = d2 * e11 - d1 * e12;
    if (!(v_num > 0.0f)) return false;
    return ((e12 * e12 + u_num) - (e22 * e11) + v_num) < 0.0f;
}

// Bit-exact point-to-segment squared distance matching sub_004711d0(this=p, a, b).
inline float fast_seg_dist2_004711d0(const float p[3], const float a[3], const float b[3], float t_max) {
    const float abx = b[0] - a[0];
    const float aby = b[1] - a[1];
    const float abz = b[2] - a[2];
    if (abx == 0.0f && aby == 0.0f && abz == 0.0f) {
        const float dx = a[0] - p[0], dy = a[1] - p[1], dz = a[2] - p[2];
        return dx * dx + dy * dy + dz * dz;
    }
    const float apx = a[0] - p[0];
    const float apy = a[1] - p[1];
    const float paz = (-a[2]) + p[2];
    const float num = (-(abx * apx)) + ((-(aby * apy)) + paz * abz);
    const float den = abx * abx + aby * aby + abz * abz;
    const float t = num / den;
    if (0.0f > t) {
        const float dz = a[2] - p[2];
        return apx * apx + apy * apy + dz * dz;
    }
    if (t > t_max) {
        const float dx = b[0] - p[0], dy = b[1] - p[1], dz = b[2] - p[2];
        return dx * dx + dy * dy + dz * dz;
    }
    const float cx = (a[0] + abx * t) - p[0];
    const float cy = (a[1] + aby * t) - p[1];
    const float cz = (a[2] + abz * t) - p[2];
    return cx * cx + cy * cy + cz * cz;
}

// Skip culled submeshes natively at L_00457e2c in sub_00457960. Returns true if all submeshes finished.
inline bool fast_sub_00457960_skip_submeshes(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t mesh = mem_r32(mem, ctx->ebx + 0x10u);
    const int32_t sub_cnt = static_cast<int32_t>(mem_r32(mem, mesh + 0x64u));
    int32_t idx = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x120u));
    if (idx >= sub_cnt) return true;
    const uint32_t sub_arr = mem_r32(mem, mesh + 0x68u);
    float off[3], q[3];
    std::memcpy(off, guest_read_ptr(mem, ctx->ebp - 0x35cu, 12u), 12u);
    std::memcpy(q, guest_read_ptr(mem, ctx->ebp - 0x3acu, 12u), 12u);
    const double q_rad = static_cast<double>(mem_rf32(mem, ctx->ebx + 0x14u)) + mem_rf64(mem, 0x0059bdc0u);

    while (idx < sub_cnt) {
        const uint32_t sb = sub_arr + static_cast<uint32_t>(idx) * 0x74u;
        float sc[4];
        std::memcpy(sc, guest_read_ptr(mem, sb, 16u), 16u);
        const float dx = (sc[0] + off[0]) - q[0];
        const float dy = (sc[1] + off[1]) - q[1];
        const float dz = (sc[2] + off[2]) - q[2];
        const double d2 = static_cast<double>(dx * dx + dy * dy + dz * dz);
        const double sum = q_rad + static_cast<double>(sc[3]);
        if (!(d2 > sum * sum)) break;
        ++idx;
    }
    mem_w32(mem, ctx->ebp - 0x120u, static_cast<uint32_t>(idx));
    return idx >= sub_cnt;
}

// Native sphere + triangle narrow-phase scanner for sub_00457960 L_00457ee0.
// Returns: 0 = submesh done (-> L_00458eee), 1 = interior hit (-> L_fast_457960_hit_interior),
//          2 = edge hit (-> L_00458a09), 3 = fallback to lifted code.
inline int fast_sub_00457960_advance_to_hit(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    if (mem_r32(mem, ctx->ebp - 0x134u) != 0u) return 3;
    int32_t j = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x308u));
    const uint32_t mesh = mem_r32(mem, ctx->ebx + 0x10u);
    const uint32_t idx = mem_r32(mem, ctx->ebp - 0x120u);
    const uint32_t cnt_arr = mem_r32(mem, mesh + 0x6cu);
    const int32_t tri_cnt = static_cast<int32_t>(mem_r32(mem, cnt_arr + 8u * idx));
    if (j >= tri_cnt) return 0;

    const uint32_t sph_arr = mem_r32(mem, mesh + 0x70u);
    const uint32_t sph_base = mem_r32(mem, sph_arr + 8u * idx + 4u);
    int32_t k = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x304u));
    if (k < 0) return 3;

    const uint64_t rem_tris = static_cast<uint64_t>(static_cast<int64_t>(tri_cnt) - j + 2) / 3u;
    const uint64_t sph_bytes = rem_tris * 16u;
    const uint32_t start_va = sph_base + static_cast<uint32_t>(k) * 16u;
    if (sph_bytes == 0u || sph_bytes > GuestArena::kArenaSize ||
        !guest_in_bounds(start_va, static_cast<uint32_t>(sph_bytes))) {
        return 3;
    }

    const uint32_t idx_base = mem_r32(mem, cnt_arr + 8u * idx + 4u);
    const uint32_t sub_base = mem_r32(mem, mesh + 0x68u) + idx * 0x74u;
    const uint32_t vtx_base = mem_r32(mem, sub_base + 0x70u);
    if (idx_base == 0u || vtx_base == 0u) return 3;

    float off[3], q[3];
    std::memcpy(off, guest_read_ptr(mem, ctx->ebp - 0x35cu, 12u), 12u);
    std::memcpy(q, guest_read_ptr(mem, ctx->ebp - 0x3acu, 12u), 12u);
    const double q_rad = static_cast<double>(mem_rf32(mem, ctx->ebx + 0x14u));
    const double q_rad2 = static_cast<double>(mem_rf32(mem, ctx->ebp - 0x124u));
    const bool has_xform = (mem_r32(mem, ctx->ebp - 0x128u) != 0u);
    float xmat[16];
    if (has_xform) {
        std::memcpy(xmat, guest_read_ptr(mem, mesh + 0x24cu, 64u), 64u);
    }
    const uint32_t out_norm_va = mem_r32(mem, ctx->ebx + 0x2cu);
    const float seg_t_max = mem_rf32(mem, 0x0059cabcu);

    const uint8_t* sp = guest_ptr(mem, start_va);
    uint32_t tested_add = 0u;
    uint32_t plane_add = 0u;

    while (j < tri_cnt) {
        const uint32_t skipped = skip_spheres_offset_neon(sp, j, k, tri_cnt, off, q, q_rad);
        tested_add += skipped;
        if (j >= tri_cnt) break;

        ++tested_add;
        uint32_t vi[3];
        std::memcpy(vi, guest_read_ptr(mem, idx_base + 4u * static_cast<uint32_t>(j), 12u), 12u);
        float v0[3], v1[3], v2[3];
        std::memcpy(v0, guest_read_ptr(mem, vtx_base + vi[0] * 0x70u, 12u), 12u);
        std::memcpy(v1, guest_read_ptr(mem, vtx_base + vi[1] * 0x70u, 12u), 12u);
        std::memcpy(v2, guest_read_ptr(mem, vtx_base + vi[2] * 0x70u, 12u), 12u);

        if (has_xform) {
            transform_vec3_mat4(v0, xmat, v0);
            transform_vec3_mat4(v1, xmat, v1);
            transform_vec3_mat4(v2, xmat, v2);
        } else {
            v0[0] += off[0]; v0[1] += off[1]; v0[2] += off[2];
            v1[0] += off[0]; v1[1] += off[1]; v1[2] += off[2];
            v2[0] += off[0]; v2[1] += off[1]; v2[2] += off[2];
        }

        // Plane matching fast_inline_sub_00471600(out, p1=v0, p0=v1, p2=v2)
        const float ux = v0[0] - v1[0], uy = v0[1] - v1[1], uz = v0[2] - v1[2];
        const float vx = v2[0] - v1[0], vy = v2[1] - v1[1], vz = v2[2] - v1[2];
        const float nx = uy * vz - uz * vy;
        const float ny = uz * vx - vz * ux;
        const float nz = ux * vy - uy * vx;
        const float pd = -(v1[0] * nx + v1[1] * ny + v1[2] * nz);

        if (!(nx == 0.0f && ny == 0.0f && nz == 0.0f && pd == 0.0f)) {
            const float num = q[0] * nx + pd + q[1] * ny + q[2] * nz;
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            const float pdist = std::fabs(num / len);
            if (static_cast<double>(pdist) < q_rad) {
                if (out_norm_va != 0u) {
                    const float n3[3] = {nx, ny, nz};
                    std::memcpy(guest_write_ptr(mem, out_norm_va, 12u), n3, 12u);
                }
                ++plane_add;

                int hit_kind = 0;
                float hit_val = pdist;
                if (fast_point_in_tri_00470b00(q, v0, v1, v2)) {
                    hit_kind = 1;
                } else {
                    float d2 = fast_seg_dist2_004711d0(q, v0, v1, seg_t_max);
                    if (static_cast<double>(d2) < q_rad2) {
                        hit_kind = 2;
                        hit_val = d2;
                    } else {
                        d2 = fast_seg_dist2_004711d0(q, v0, v2, seg_t_max);
                        if (static_cast<double>(d2) < q_rad2) {
                            hit_kind = 2;
                            hit_val = d2;
                        } else {
                            d2 = fast_seg_dist2_004711d0(q, v2, v1, seg_t_max);
                            if (static_cast<double>(d2) < q_rad2) {
                                hit_kind = 2;
                                hit_val = d2;
                            }
                        }
                    }
                }

                if (hit_kind != 0) {
                    mem_w32(mem, ctx->ebp - 0x308u, static_cast<uint32_t>(j));
                    mem_w32(mem, ctx->ebp - 0x304u, static_cast<uint32_t>(k));
                    mem_w32(mem, 0x02d8b778u, mem_r32(mem, 0x02d8b778u) + tested_add);
                    mem_w32(mem, 0x02d8b77cu, mem_r32(mem, 0x02d8b77cu) + plane_add);
                    mem_w32(mem, ctx->ebp - 0x11cu, vi[0]);
                    mem_w32(mem, ctx->ebp - 0x118u, vi[1]);
                    mem_w32(mem, ctx->ebp - 0x114u, vi[2]);
                    std::memcpy(guest_write_ptr(mem, ctx->ebp - 0x38cu, 12u), v0, 12u);
                    std::memcpy(guest_write_ptr(mem, ctx->ebp - 0x37cu, 12u), v1, 12u);
                    std::memcpy(guest_write_ptr(mem, ctx->ebp - 0x36cu, 12u), v2, 12u);
                    const float pl[4] = {nx, ny, nz, pd};
                    std::memcpy(guest_write_ptr(mem, ctx->ebp - 0x2e4u, 16u), pl, 16u);
                    mem_wf32(mem, ctx->ebp - 0x110u, hit_val);
                    return hit_kind;
                }
            }
        }

        j += 3;
        ++k;
        sp += 16;
    }

    mem_w32(mem, ctx->ebp - 0x308u, static_cast<uint32_t>(j));
    mem_w32(mem, ctx->ebp - 0x304u, static_cast<uint32_t>(k));
    if (tested_add != 0u) mem_w32(mem, 0x02d8b778u, mem_r32(mem, 0x02d8b778u) + tested_add);
    if (plane_add != 0u) mem_w32(mem, 0x02d8b77cu, mem_r32(mem, 0x02d8b77cu) + plane_add);
    return 0;
}

// Native narrow-phase scanner for sub_00457960 no-sphere path (L_00458f23).
// Returns: 0 = submesh done (-> L_0045a0d1), 1 = interior hit (-> L_fast_457960_nosph_hit_interior),
//          2 = edge hit (-> L_00459baa), 3 = fallback to lifted code.
inline int fast_sub_00457960_nosph_advance_to_hit(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    if (mem_r32(mem, ctx->ebp - 0x134u) != 0u) return 3;
    int32_t j = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x2f8u));
    int32_t k = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x2f4u));
    const uint32_t mesh = mem_r32(mem, ctx->ebx + 0x10u);
    const uint32_t idx = mem_r32(mem, ctx->ebp - 0x120u);
    const uint32_t cnt_arr = mem_r32(mem, mesh + 0x6cu);
    const int32_t tri_cnt = static_cast<int32_t>(mem_r32(mem, cnt_arr + 8u * idx));
    if (j >= tri_cnt) return 0;

    const uint32_t idx_base = mem_r32(mem, cnt_arr + 8u * idx + 4u);
    const uint32_t sub_base = mem_r32(mem, mesh + 0x68u) + idx * 0x74u;
    const uint32_t vtx_base = mem_r32(mem, sub_base + 0x70u);
    if (idx_base == 0u || vtx_base == 0u) return 3;

    float off[3], q[3];
    std::memcpy(off, guest_read_ptr(mem, ctx->ebp - 0x35cu, 12u), 12u);
    std::memcpy(q, guest_read_ptr(mem, ctx->ebp - 0x3acu, 12u), 12u);
    const double q_rad = static_cast<double>(mem_rf32(mem, ctx->ebx + 0x14u));
    const double q_rad2 = static_cast<double>(mem_rf32(mem, ctx->ebp - 0x124u));
    const uint32_t out_norm_va = mem_r32(mem, ctx->ebx + 0x2cu);
    const float seg_t_max = mem_rf32(mem, 0x0059cabcu);

    // Determine vertex transform mode (hoisted out of triangle loop!)
    int xform_mode = 0; // 0 = +off, 1 = mat4 (xmat), 2 = raw (no transform when 9c!=0 && 9c[40]!=0 && 704==0)
    float xmat[16];
    const uint32_t mesh_9c = mem_r32(mem, mesh + 0x9cu);
    if (mesh_9c != 0u && mem_r32(mem, mesh_9c + 0x40u) != 0u) {
        const uint32_t skel = mem_r32(mem, mesh + 0x704u);
        if (skel != 0u) {
            float m_bone[16], m_node[16];
            std::memcpy(m_bone, guest_read_ptr(mem, skel + 0x8818u, 64u), 64u);
            std::memcpy(m_node, guest_read_ptr(mem, mesh + 0x24cu, 64u), 64u);
            mul_mat4(m_bone, m_node, xmat);
            xform_mode = 1;
        } else {
            xform_mode = 2;
        }
    } else if (mem_r32(mem, ctx->ebp - 0x128u) != 0u) {
        std::memcpy(xmat, guest_read_ptr(mem, mesh + 0x24cu, 64u), 64u);
        xform_mode = 1;
    }

    uint32_t tested_add = 0u;
    uint32_t plane_add = 0u;
    const bool inc_mat_counter = (mesh_9c != 0u && mem_r32(mem, mesh_9c + 0x40u) != 0u &&
                                  mem_r32(mem, mesh + 0x704u) != 0u);

    while (j < tri_cnt) {
        ++tested_add;
        uint32_t vi[3];
        std::memcpy(vi, guest_read_ptr(mem, idx_base + 4u * static_cast<uint32_t>(j), 12u), 12u);
        float v0[3], v1[3], v2[3];
        std::memcpy(v0, guest_read_ptr(mem, vtx_base + vi[0] * 0x70u, 12u), 12u);
        std::memcpy(v1, guest_read_ptr(mem, vtx_base + vi[1] * 0x70u, 12u), 12u);
        std::memcpy(v2, guest_read_ptr(mem, vtx_base + vi[2] * 0x70u, 12u), 12u);

        if (xform_mode == 1) {
            transform_vec3_mat4(v0, xmat, v0);
            transform_vec3_mat4(v1, xmat, v1);
            transform_vec3_mat4(v2, xmat, v2);
        } else if (xform_mode == 0) {
            v0[0] += off[0]; v0[1] += off[1]; v0[2] += off[2];
            v1[0] += off[0]; v1[1] += off[1]; v1[2] += off[2];
            v2[0] += off[0]; v2[1] += off[1]; v2[2] += off[2];
        }

        const float ux = v0[0] - v1[0], uy = v0[1] - v1[1], uz = v0[2] - v1[2];
        const float vx = v2[0] - v1[0], vy = v2[1] - v1[1], vz = v2[2] - v1[2];
        const float nx = uy * vz - uz * vy;
        const float ny = uz * vx - vz * ux;
        const float nz = ux * vy - uy * vx;
        const float pd = -(v1[0] * nx + v1[1] * ny + v1[2] * nz);

        if (!(nx == 0.0f && ny == 0.0f && nz == 0.0f && pd == 0.0f)) {
            const float num = q[0] * nx + pd + q[1] * ny + q[2] * nz;
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            const float pdist = std::fabs(num / len);
            if (static_cast<double>(pdist) < q_rad) {
                if (out_norm_va != 0u) {
                    const float n3[3] = {nx, ny, nz};
                    std::memcpy(guest_write_ptr(mem, out_norm_va, 12u), n3, 12u);
                }
                ++plane_add;

                int hit_kind = 0;
                float hit_val = pdist;
                if (fast_point_in_tri_00470b00(q, v0, v1, v2)) {
                    hit_kind = 1;
                } else {
                    float d2 = fast_seg_dist2_004711d0(q, v0, v1, seg_t_max);
                    if (static_cast<double>(d2) < q_rad2) {
                        hit_kind = 2;
                        hit_val = d2;
                    } else {
                        d2 = fast_seg_dist2_004711d0(q, v0, v2, seg_t_max);
                        if (static_cast<double>(d2) < q_rad2) {
                            hit_kind = 2;
                            hit_val = d2;
                        } else {
                            d2 = fast_seg_dist2_004711d0(q, v2, v1, seg_t_max);
                            if (static_cast<double>(d2) < q_rad2) {
                                hit_kind = 2;
                                hit_val = d2;
                            }
                        }
                    }
                }

                if (hit_kind != 0) {
                    mem_w32(mem, ctx->ebp - 0x2f8u, static_cast<uint32_t>(j));
                    mem_w32(mem, ctx->ebp - 0x2f4u, static_cast<uint32_t>(k));
                    mem_w32(mem, 0x02d8b778u, mem_r32(mem, 0x02d8b778u) + tested_add);
                    mem_w32(mem, 0x02d8b77cu, mem_r32(mem, 0x02d8b77cu) + plane_add);
                    if (inc_mat_counter) mem_w32(mem, 0x02d13f60u, mem_r32(mem, 0x02d13f60u) + tested_add * 3u);
                    mem_w32(mem, ctx->ebp - 0x11cu, vi[0]);
                    mem_w32(mem, ctx->ebp - 0x118u, vi[1]);
                    mem_w32(mem, ctx->ebp - 0x114u, vi[2]);
                    std::memcpy(guest_write_ptr(mem, ctx->ebp - 0x38cu, 12u), v0, 12u);
                    std::memcpy(guest_write_ptr(mem, ctx->ebp - 0x37cu, 12u), v1, 12u);
                    std::memcpy(guest_write_ptr(mem, ctx->ebp - 0x36cu, 12u), v2, 12u);
                    const float pl[4] = {nx, ny, nz, pd};
                    std::memcpy(guest_write_ptr(mem, ctx->ebp - 0x2e4u, 16u), pl, 16u);
                    mem_wf32(mem, ctx->ebp - 0x110u, hit_val);
                    return hit_kind;
                }
            }
        }

        j += 3;
        ++k;
    }

    mem_w32(mem, ctx->ebp - 0x2f8u, static_cast<uint32_t>(j));
    mem_w32(mem, ctx->ebp - 0x2f4u, static_cast<uint32_t>(k));
    if (tested_add != 0u) {
        mem_w32(mem, 0x02d8b778u, mem_r32(mem, 0x02d8b778u) + tested_add);
        if (inc_mat_counter) mem_w32(mem, 0x02d13f60u, mem_r32(mem, 0x02d13f60u) + tested_add * 3u);
    }
    if (plane_add != 0u) mem_w32(mem, 0x02d8b77cu, mem_r32(mem, 0x02d8b77cu) + plane_add);
    return 0;
}

// Fast native entity broadphase scan for sub_0040f790 (L_0040fb59..L_0040fe05).
inline bool fast_sub_0040f790_find_next_entity(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t esi = ctx->esi;
    if (mem_r32(mem, esi + 0x49cu) != 0u) {
        ctx->ebx = 0x100u;
        return false;
    }
    const uint32_t self_node = mem_r32(mem, esi + 0x3e8u);
    const float min_scale = mem_rf32(mem, 0x0059b01cu);
    const float self_r1 = mem_rf32(mem, esi + 0x4a4u);
    const float self_r2 = mem_rf32(mem, esi + 0x4a8u);
    const float self_x = mem_rf32(mem, ctx->esp + 0x6cu);
    const float self_y = mem_rf32(mem, ctx->esp + 0x70u);

    uint32_t ebx = ctx->ebx;
    while (ebx < 0x100u) {
        const uint32_t node = mem_r32(mem, 0x00671fe0u + 4u * ebx);
        if (node != 0u && node != self_node &&
            mem_r8(mem, node + 0x1899u) != 0u &&
            mem_r32(mem, node + 0xa8u) != 0u) {
            const uint32_t ent = mem_r32(mem, node + 0xb8u);
            if (ent != 0u &&
                mem_rf32(mem, ent + 0x18cu) != 0.0f &&
                mem_rf32(mem, node + 0x1fcu) > min_scale &&
                (mem_r32(mem, ent + 0x10u) & 0x40000u) == 0u) {
                float ox = mem_rf32(mem, node + 0x24cu + 0x30u);
                float oy = mem_rf32(mem, node + 0x24cu + 0x34u);
                if (ox == 0.0f) ox = 0.0f;
                if (oy == 0.0f) oy = 0.0f;
                const float dx = self_x - ox;
                const float dy = self_y - oy;
                const float d2 = dx * dx + dy * dy;
                const float r1 = mem_rf32(mem, ent + 0x4a4u) + self_r1;
                if (r1 * r1 > d2) {
                    const float r2 = mem_rf32(mem, ent + 0x4a8u) + self_r2;
                    if (r2 * r2 > d2) {
                        ctx->ebx = ebx;
                        ctx->edi = mem_r32(mem, ctx->ebp + 0xcu);
                        ctx->edx = mem_r32(mem, ctx->ebp + 0x28u);
                        return true;
                    }
                }
            }
        }
        ++ebx;
    }
    ctx->ebx = 0x100u;
    return false;
}

inline bool fast_sub_00457960_skip_spheres_neon(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    if (mem_r32(mem, ctx->ebp - 0x134u) != 0u) return false;
    int32_t j = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x308u));
    const uint32_t mesh = mem_r32(mem, ctx->ebx + 0x10u);
    const uint32_t idx = mem_r32(mem, ctx->ebp - 0x120u);
    const uint32_t cnt_arr = mem_r32(mem, mesh + 0x6cu);
    const int32_t tri_cnt = static_cast<int32_t>(mem_r32(mem, cnt_arr + 8u * idx));
    if (j >= tri_cnt) return true;

    const uint32_t sph_arr = mem_r32(mem, mesh + 0x70u);
    const uint32_t sph_base = mem_r32(mem, sph_arr + 8u * idx + 4u);
    int32_t k = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x304u));
    if (k < 0) return false;
    const uint64_t rem_tris = static_cast<uint64_t>(static_cast<int64_t>(tri_cnt) - j + 2) / 3u;
    const uint64_t sph_bytes = rem_tris * 16u;
    const uint32_t start_va = sph_base + static_cast<uint32_t>(k) * 16u;
    if (sph_bytes == 0u || sph_bytes > GuestArena::kArenaSize ||
        !guest_in_bounds(start_va, static_cast<uint32_t>(sph_bytes))) {
        return false;
    }

    float off[3], q[3];
    std::memcpy(off, guest_read_ptr(mem, ctx->ebp - 0x35cu, 12u), 12u);
    std::memcpy(q, guest_read_ptr(mem, ctx->ebp - 0x3acu, 12u), 12u);
    const double q_rad = static_cast<double>(mem_rf32(mem, ctx->ebx + 0x14u));

    const uint8_t* sp = guest_ptr(mem, start_va);
    const uint32_t skipped = skip_spheres_offset_neon(sp, j, k, tri_cnt, off, q, q_rad);
    if (skipped > 0u) {
        mem_w32(mem, ctx->ebp - 0x308u, static_cast<uint32_t>(j));
        mem_w32(mem, ctx->ebp - 0x304u, static_cast<uint32_t>(k));
        mem_w32(mem, 0x02d8b778u, mem_r32(mem, 0x02d8b778u) + skipped);
    }
    return j >= tri_cnt;
}

inline bool fast_sub_0045c890_skip_spheres_neon(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    int32_t j = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x1c8u));
    const uint32_t mesh = mem_r32(mem, ctx->ebp - 0x23cu);
    const uint32_t idx = mem_r32(mem, ctx->ebp - 0x148u);
    const uint32_t cnt_arr = mem_r32(mem, mesh + 0x6cu);
    const int32_t tri_cnt = static_cast<int32_t>(mem_r32(mem, cnt_arr + 8u * idx));
    if (j >= tri_cnt) return true;

    const uint32_t sph_arr = mem_r32(mem, mesh + 0x70u);
    const uint32_t sph_base = mem_r32(mem, sph_arr + 8u * idx + 4u);
    int32_t k = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x19cu));
    if (k < 0) return false;
    const uint64_t rem_tris = static_cast<uint64_t>(static_cast<int64_t>(tri_cnt) - j + 2) / 3u;
    const uint64_t sph_bytes = rem_tris * 16u;
    const uint32_t start_va = sph_base + static_cast<uint32_t>(k) * 16u;
    if (sph_bytes == 0u || sph_bytes > GuestArena::kArenaSize ||
        !guest_in_bounds(start_va, static_cast<uint32_t>(sph_bytes))) {
        return false;
    }

    float off[3], q[3];
    std::memcpy(off, guest_read_ptr(mem, ctx->ebp - 0x1e8u, 12u), 12u);
    std::memcpy(q, guest_read_ptr(mem, ctx->ebp - 0x228u, 12u), 12u);
    const double q_rad = static_cast<double>(mem_rf32(mem, ctx->ebx + 0xcu));

    const uint8_t* sp = guest_ptr(mem, start_va);
    const uint32_t skipped = skip_spheres_offset_neon(sp, j, k, tri_cnt, off, q, q_rad);
    if (skipped > 0u) {
        mem_w32(mem, ctx->ebp - 0x1c8u, static_cast<uint32_t>(j));
        mem_w32(mem, ctx->ebp - 0x19cu, static_cast<uint32_t>(k));
        mem_w32(mem, 0x02d8b778u, mem_r32(mem, 0x02d8b778u) + skipped);
    }
    return j >= tri_cnt;
}

inline bool fast_sub_0044c3d0_skip_spheres_neon(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    int32_t j = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x188u));
    const uint32_t mesh = mem_r32(mem, ctx->ebp - 0x1fcu);
    const uint32_t idx = mem_r32(mem, ctx->ebp - 0x118u);
    const uint32_t cnt_arr = mem_r32(mem, mesh + 0x6cu);
    const int32_t tri_cnt = static_cast<int32_t>(mem_r32(mem, cnt_arr + 8u * idx));
    if (j >= tri_cnt) return true;

    const uint32_t sph_arr = mem_r32(mem, mesh + 0x70u);
    const uint32_t sph_base = mem_r32(mem, sph_arr + 8u * idx + 4u);
    int32_t k = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x16cu));
    if (k < 0) return false;
    const uint64_t rem_tris = static_cast<uint64_t>(static_cast<int64_t>(tri_cnt) - j + 2) / 3u;
    const uint64_t sph_bytes = rem_tris * 16u;
    const uint32_t start_va = sph_base + static_cast<uint32_t>(k) * 16u;
    if (sph_bytes == 0u || sph_bytes > GuestArena::kArenaSize ||
        !guest_in_bounds(start_va, static_cast<uint32_t>(sph_bytes))) {
        return false;
    }

    const float zero_off[3] = {0.0f, 0.0f, 0.0f};
    float q[3];
    std::memcpy(q, guest_read_ptr(mem, ctx->ebp - 0x1e8u, 12u), 12u);
    const double q_rad = static_cast<double>(mem_rf32(mem, ctx->ebx + 0xcu));

    const uint8_t* sp = guest_ptr(mem, start_va);
    const uint32_t skipped = skip_spheres_offset_neon(sp, j, k, tri_cnt, zero_off, q, q_rad);
    if (skipped > 0u) {
        mem_w32(mem, ctx->ebp - 0x188u, static_cast<uint32_t>(j));
        mem_w32(mem, ctx->ebp - 0x16cu, static_cast<uint32_t>(k));
        mem_w32(mem, 0x02d8b778u, mem_r32(mem, 0x02d8b778u) + skipped);
    }
    return j >= tri_cnt;
}

// Native recursive reset for sub_00465ac0 (clears node->0xa8 = 0 across subtree).
inline void fast_sub_00465ac0_dispatch(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    auto walk = [&](auto&& self, uint32_t node) -> void {
        mem_w32(mem, node + 0xa8u, 0u);
        const int32_t cnt = static_cast<int32_t>(mem_r32(mem, node + 0x74cu));
        for (int32_t i = 0; i < cnt; ++i) {
            self(self, mem_r32(mem, node + 0x1750u + 4u * static_cast<uint32_t>(i)));
        }
    };
    walk(walk, ctx->ecx);
    ctx->eax = 1u;
    ctx->esp += 4u;
}

// Native early-out, already-updated, and rigid-node NEON tree walker for sub_00465b10.
// Avoids 11 KiB __chkstk frames & lifted jumps to sub_0046f631/sub_0046f37b on ~90% of scene nodes.
inline void fast_sub_00465b10_dispatch(GuestCtx* __restrict ctx, uint8_t* __restrict mem,
                                       HleDispatcher* __restrict hle, RecompFnPtr leaf_fn) {
    const uint32_t orig_esp = ctx->esp;
    const uint32_t root = ctx->ecx;
    uint32_t args[6];
    std::memcpy(args, guest_read_ptr(mem, orig_esp + 4u, sizeof(args)), sizeof(args));
    const float ref_2b8 = mem_rf32(mem, 0x0059c26cu);

    auto walk = [&](auto&& self, uint32_t node, uint32_t a0, uint32_t a1, uint32_t a2,
                    uint32_t a3, uint32_t a4, uint32_t a5) -> void {
        const uint32_t pbc = mem_r32(mem, node + 0xbcu);
        if (pbc != 0u) a3 = mem_r32(mem, pbc);
        const uint32_t flags = mem_r32(mem, node + 0xacu);
        if ((flags & 0x8000u) != 0u) return;
        const uint8_t is_bone = mem_r8(mem, node + 0x700u);
        if (a4 == 0u && is_bone != 0u) return;
        if (mem_r32(mem, node + 0xa8u) != 0u) {
            const uint32_t next_a4 = (is_bone != 0u && a4 != 0u) ? (mem_r32(mem, node + 0x704u) + 0x40u) : a4;
            const int32_t cnt = static_cast<int32_t>(mem_r32(mem, node + 0x74cu));
            for (int32_t i = 0; i < cnt; ++i) {
                const uint32_t child = mem_r32(mem, node + 0x1750u + 4u * static_cast<uint32_t>(i));
                self(self, child, node + 0x24cu, a1, a2, a3, next_a4, 0u);
                if (ctx->halted) return;
            }
            return;
        }

        // Fast native rigid-node path: non-bone, no custom controllers, no anim curves, no IK/physics/billboard/skin.
        bool fast_rigid = (is_bone == 0u) &&
                          ((flags & 0x4c7001u) == 0u) &&
                          (((flags & 0x0e00u) == 0u) || ((flags & 0x4000000u) == 0u)) &&
                          (mem_r32(mem, node + 0x2a8u) == 0u) &&
                          (mem_r32(mem, node + 0x704u) == 0u);
        if (fast_rigid) {
            for (uint32_t k = 6u; k < 12u; ++k) {
                if (mem_r32(mem, node + 0xc0u + 4u * k) != 0u) {
                    fast_rigid = false;
                    break;
                }
            }
        }
        if (fast_rigid) {
            mem_w32(mem, 0x02d13f04u, mem_r32(mem, 0x02d13f04u) + 1u);
            if (mem_rf32(mem, node + 0x2b8u) == ref_2b8) {
                const float ones[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                std::memcpy(guest_write_ptr(mem, node + 0x2acu, 16u), ones, 16u);
            }
            const float zeros[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            std::memcpy(guest_write_ptr(mem, node + 0x2bcu, 16u), zeros, 16u);
            mem_w32(mem, node + 0x2ccu, a3);

            float local_m[16]{}, parent_m[16]{}, world_m[16]{};
            const uint32_t key_tbl = mem_r32(mem, node + 0x290u);
            if (key_tbl != 0u) {
                const int32_t sa3 = static_cast<int32_t>(a3);
                uint32_t idx = 0u;
                if (sa3 < 0) {
                    const int32_t neg = -sa3;
                    idx = static_cast<uint32_t>(neg > 15 ? 15 : neg);
                } else {
                    const int32_t cnt_m = static_cast<int32_t>(mem_r32(mem, node + 0x294u));
                    idx = static_cast<uint32_t>((sa3 < cnt_m) ? sa3 : (cnt_m - 1));
                }
                std::memcpy(local_m, guest_read_ptr(mem, key_tbl + (idx << 6), 64u), 64u);
            } else {
                std::memcpy(local_m, guest_read_ptr(mem, node + 0x1ccu, 64u), 64u);
            }
            local_m[12] += mem_rf32(mem, node + 0x298u);
            local_m[13] += mem_rf32(mem, node + 0x29cu);
            local_m[14] += mem_rf32(mem, node + 0x2a0u);
            std::memcpy(parent_m, guest_read_ptr(mem, a0, 64u), 64u);
            mat4_mul_fast(local_m, parent_m, world_m);
            std::memcpy(guest_write_ptr(mem, node + 0x24cu, 64u), world_m, 64u);
            mem_w32(mem, node + 0xa8u, 1u);

            const int32_t cnt = static_cast<int32_t>(mem_r32(mem, node + 0x74cu));
            for (int32_t i = 0; i < cnt; ++i) {
                const uint32_t child = mem_r32(mem, node + 0x1750u + 4u * static_cast<uint32_t>(i));
                self(self, child, node + 0x24cu, a1, a2, a3, a4, a5);
                if (ctx->halted) return;
            }
            return;
        }

        const uint32_t cargs[6] = {a0, a1, a2, a3, a4, a5};
        ctx->esp -= 24u;
        std::memcpy(guest_write_ptr(mem, ctx->esp, 24u), cargs, 24u);
        push32(ctx, mem, 0x00465cb5u);
        ctx->ecx = node;
        leaf_fn(ctx, mem, hle);
    };

    walk(walk, root, args[0], args[1], args[2], args[3], args[4], args[5]);
    if (ctx->halted) return;
    ctx->eax = 0u;
    set_flags_logic<uint32_t>(ctx, 0u);
    ctx->esp = orig_esp + 28u;
}

} // namespace zweinx::runtime
