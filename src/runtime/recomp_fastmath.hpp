#pragma once

#include "runtime/guest_cpu.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace zweinx::runtime {

inline void fast_inline_sub_004763d0(GuestCtx* __restrict /*ctx*/, uint8_t* __restrict /*mem*/) {}
inline void fast_sub_004763d0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_004763d0(ctx, mem);
}

inline void fast_inline_sub_00477610(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t dst = ctx->ecx;
    ctx->eax = dst;
    static constexpr uint8_t kZero16[16]{};
    std::memcpy(guest_write_ptr(mem, dst, 16u), kZero16, 16u);
}
inline void fast_sub_00477610(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00477610(ctx, mem);
}

inline void fast_inline_sub_004779a0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t src = mem_r32(mem, ctx->esp);
    const uint32_t dst = ctx->ecx;
    if (guest_in_bounds(dst, 16u) && guest_in_bounds(src, 16u)) {
        std::memmove(guest_ptr(mem, dst), guest_ptr(mem, src), 16u);
    }
    ctx->eax = mem_r32(mem, src + 12u);
    ctx->esp += 4u;
}
inline void fast_sub_004779a0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_004779a0(ctx, mem);
}

inline void fast_inline_sub_004779c0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out = mem_r32(mem, ctx->esp);
    const uint32_t mat = ctx->ecx;
    float v[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    if (mat != 0u && (mat + 0x30u) != 0u && guest_in_bounds(mat + 0x30u, 12u)) {
        std::memcpy(v, guest_ptr(mem, mat + 0x30u), 12u);
        if (v[0] == 0.0f) v[0] = 0.0f;
        if (v[1] == 0.0f) v[1] = 0.0f;
        if (v[2] == 0.0f) v[2] = 0.0f;
    }
    std::memcpy(guest_write_ptr(mem, out, 16u), v, 16u);
    ctx->eax = out;
    ctx->esp += 4u;
}
inline void fast_sub_004779c0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_004779c0(ctx, mem);
}

inline void fast_inline_sub_0046ff60(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t psrc = mem_r32(mem, ctx->esp);
    const uint32_t v = mem_r32(mem, psrc);
    const uint32_t dst = ctx->ecx;
    const uint32_t a[4] = {v, v, v, v};
    std::memcpy(guest_write_ptr(mem, dst, 16u), a, 16u);
    ctx->eax = v;
    ctx->esp += 4u;
}
inline void fast_sub_0046ff60(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0046ff60(ctx, mem);
}

inline void fast_inline_sub_0046fde0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out = mem_r32(mem, ctx->esp);
    const uint32_t rhs = mem_r32(mem, ctx->esp + 4u);
    const uint32_t lhs = ctx->ecx;
    float a[4], b[4], r[4];
    std::memcpy(a, guest_read_ptr(mem, lhs, 16u), 16u);
    std::memcpy(b, guest_read_ptr(mem, rhs, 16u), 16u);
#if defined(__aarch64__)
    vst1q_f32(r, vaddq_f32(vld1q_f32(a), vld1q_f32(b)));
#else
    r[0] = a[0] + b[0]; r[1] = a[1] + b[1]; r[2] = a[2] + b[2]; r[3] = a[3] + b[3];
#endif
    std::memcpy(guest_write_ptr(mem, out, 16u), r, 16u);
    ctx->eax = out;
    ctx->esp += 8u;
}
inline void fast_sub_0046fde0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0046fde0(ctx, mem);
}

inline void fast_inline_sub_0046fe30(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out = mem_r32(mem, ctx->esp);
    const uint32_t rhs = mem_r32(mem, ctx->esp + 4u);
    const uint32_t lhs = ctx->ecx;
    float a[4], b[4], r[4];
    std::memcpy(a, guest_read_ptr(mem, lhs, 16u), 16u);
    std::memcpy(b, guest_read_ptr(mem, rhs, 16u), 16u);
#if defined(__aarch64__)
    vst1q_f32(r, vsubq_f32(vld1q_f32(a), vld1q_f32(b)));
#else
    r[0] = a[0] - b[0]; r[1] = a[1] - b[1]; r[2] = a[2] - b[2]; r[3] = a[3] - b[3];
#endif
    std::memcpy(guest_write_ptr(mem, out, 16u), r, 16u);
    ctx->eax = out;
    ctx->esp += 8u;
}
inline void fast_sub_0046fe30(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0046fe30(ctx, mem);
}

inline void fast_inline_sub_0046fe80(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out = mem_r32(mem, ctx->esp);
    const uint32_t rhs = mem_r32(mem, ctx->esp + 4u);
    const uint32_t lhs = ctx->ecx;
    float a[4], b[4], r[4];
    std::memcpy(a, guest_read_ptr(mem, lhs, 16u), 16u);
    std::memcpy(b, guest_read_ptr(mem, rhs, 16u), 16u);
#if defined(__aarch64__)
    vst1q_f32(r, vmulq_f32(vld1q_f32(a), vld1q_f32(b)));
#else
    r[0] = a[0] * b[0]; r[1] = a[1] * b[1]; r[2] = a[2] * b[2]; r[3] = a[3] * b[3];
#endif
    std::memcpy(guest_write_ptr(mem, out, 16u), r, 16u);
    ctx->eax = out;
    ctx->esp += 8u;
}
inline void fast_sub_0046fe80(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0046fe80(ctx, mem);
}

inline void fast_inline_sub_0046ff80(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out = mem_r32(mem, ctx->esp);
    const uint32_t b_va = mem_r32(mem, ctx->esp + 4u);
    const uint32_t a_va = mem_r32(mem, ctx->esp + 8u);
    const uint32_t c_va = mem_r32(mem, ctx->esp + 12u);
    static constexpr uint8_t kZero16[16]{};
    std::memcpy(guest_write_ptr(mem, out, 16u), kZero16, 16u);
    float a[3], b[3], c[3];
    std::memcpy(a, guest_read_ptr(mem, a_va, 12u), 12u);
    std::memcpy(b, guest_read_ptr(mem, b_va, 12u), 12u);
    std::memcpy(c, guest_read_ptr(mem, c_va, 12u), 12u);
    const float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
    const float vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
    const float r[4] = {
        vz * uy - vy * uz,
        uz * vx - vz * ux,
        vy * ux - uy * vx,
        0.0f,
    };
    std::memcpy(guest_write_ptr(mem, out, 16u), r, 16u);
    ctx->eax = out;
    ctx->ecx = b_va;
    ctx->edx = c_va;
}
inline void fast_sub_0046ff80(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0046ff80(ctx, mem);
}

inline void fast_inline_sub_004704e0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t dst = ctx->ecx;
    ctx->edx = 0u;
    set_flags_logic<uint32_t>(ctx, 0u);
    ctx->eax = dst;
    if (guest_in_bounds(dst, 64u)) {
        uint8_t* p = guest_ptr(mem, dst);
        static constexpr uint32_t kZero = 0u;
        std::memset(p + 0x00u, 0, 16u);
        std::memcpy(p + 0x10u, &kZero, 4u);
        std::memset(p + 0x18u, 0, 8u);
        std::memcpy(p + 0x20u, &kZero, 4u);
        std::memset(p + 0x28u, 0, 8u);
        std::memcpy(p + 0x30u, &kZero, 4u);
        std::memset(p + 0x38u, 0, 8u);
    }
}
inline void fast_sub_004704e0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_004704e0(ctx, mem);
}

inline void fast_inline_sub_004757e0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out = mem_r32(mem, ctx->esp);
    const uint32_t ps = mem_r32(mem, ctx->esp + 4u);
    const uint32_t lhs = ctx->ecx;
    float a[3];
    std::memcpy(a, guest_read_ptr(mem, lhs, 12u), 12u);
    const float s = mem_rf32(mem, ps);
    const float r[4] = {a[0] * s, a[1] * s, a[2] * s, 0.0f};
    std::memcpy(guest_write_ptr(mem, out, 16u), r, 16u);
    ctx->eax = out;
    ctx->esp += 8u;
}
inline void fast_sub_004757e0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_004757e0(ctx, mem);
}

inline void fast_inline_sub_00470dd0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t rhs = mem_r32(mem, ctx->esp);
    const uint32_t lhs = ctx->ecx;
    float a[3], b[3];
    std::memcpy(a, guest_read_ptr(mem, lhs, 12u), 12u);
    std::memcpy(b, guest_read_ptr(mem, rhs, 12u), 12u);
    const float dx = b[0] - a[0];
    const float dy = b[1] - a[1];
    const float dz = b[2] - a[2];
    ctx->fpu_push(static_cast<double>(dx * dx + dy * dy + dz * dz));
    ctx->eax = rhs;
    ctx->esp += 4u;
}
inline void fast_sub_00470dd0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00470dd0(ctx, mem);
}

inline void fast_inline_sub_00470e20(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t lhs = ctx->ecx;
    float a[3];
    std::memcpy(a, guest_read_ptr(mem, lhs, 12u), 12u);
    ctx->fpu_push(static_cast<double>(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]));
}
inline void fast_sub_00470e20(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00470e20(ctx, mem);
}

inline void fast_inline_sub_00474fb8(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out = ctx->eax;
    const uint32_t src = ctx->edx;
    float v[4];
    std::memcpy(v, guest_read_ptr(mem, src, 16u), 16u);
    const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len != 0.0f) {
        const float inv = 1.0f / len;
        v[0] *= inv;
        v[1] *= inv;
        v[2] *= inv;
        std::memcpy(guest_write_ptr(mem, src, 12u), v, 12u);
    } else {
        v[0] = v[1] = v[2] = v[3] = 0.0f;
        std::memcpy(guest_write_ptr(mem, src, 16u), v, 16u);
    }
    std::memcpy(guest_write_ptr(mem, out, 16u), v, 16u);
}
inline void fast_sub_00474fb8(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00474fb8(ctx, mem);
}

inline void fast_inline_sub_00474fb0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->eax = mem_r32(mem, ctx->esp);
    ctx->edx = mem_r32(mem, ctx->esp + 4u);
    fast_inline_sub_00474fb8(ctx, mem);
}
inline void fast_sub_00474fb0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00474fb0(ctx, mem);
}

inline void fast_inline_sub_00475900(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out = mem_r32(mem, ctx->esp);
    const uint32_t src = mem_r32(mem, ctx->esp + 4u);
    float s[16]{}, d[16]{};
    if (guest_in_bounds(src, 64u)) std::memcpy(s, guest_ptr(mem, src), 64u);
#if defined(__aarch64__)
    const float32x4_t r0 = vld1q_f32(s + 0);
    const float32x4_t r1 = vld1q_f32(s + 4);
    const float32x4_t r2 = vld1q_f32(s + 8);
    const float32x4_t r3 = vld1q_f32(s + 12);
    const float32x4_t t0 = vtrn1q_f32(r0, r1);
    const float32x4_t t1 = vtrn2q_f32(r0, r1);
    const float32x4_t t2 = vtrn1q_f32(r2, r3);
    const float32x4_t t3 = vtrn2q_f32(r2, r3);
    vst1q_f32(d + 0, vcombine_f32(vget_low_f32(t0), vget_low_f32(t2)));
    vst1q_f32(d + 4, vcombine_f32(vget_low_f32(t1), vget_low_f32(t3)));
    vst1q_f32(d + 8, vcombine_f32(vget_high_f32(t0), vget_high_f32(t2)));
    vst1q_f32(d + 12, vcombine_f32(vget_high_f32(t1), vget_high_f32(t3)));
#else
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            d[r * 4 + c] = s[c * 4 + r];
        }
    }
#endif
    if (guest_in_bounds(out, 64u)) std::memcpy(guest_ptr(mem, out), d, 64u);
    ctx->eax = out;
}
inline void fast_sub_00475900(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00475900(ctx, mem);
}

inline void fast_inline_sub_00476c00(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t a_va = ctx->ecx;
    const uint32_t out_va = mem_r32(mem, ctx->esp);
    const uint32_t b_va = mem_r32(mem, ctx->esp + 4u);
    float fa[16]{}, fb[16]{}, fo[16]{};
    if (guest_in_bounds(a_va, 64u)) std::memcpy(fa, guest_ptr(mem, a_va), 64u);
    if (guest_in_bounds(b_va, 64u)) std::memcpy(fb, guest_ptr(mem, b_va), 64u);
#if defined(__aarch64__)
    const float32x4_t b0 = vld1q_f32(fb + 0);
    const float32x4_t b1 = vld1q_f32(fb + 4);
    const float32x4_t b2 = vld1q_f32(fb + 8);
    const float32x4_t b3 = vld1q_f32(fb + 12);
    for (int r = 0; r < 4; ++r) {
        const float32x4_t ar = vld1q_f32(fa + r * 4);
        float32x4_t acc = vmulq_laneq_f32(b0, ar, 0);
        acc = vfmaq_laneq_f32(acc, b1, ar, 1);
        acc = vfmaq_laneq_f32(acc, b2, ar, 2);
        acc = vfmaq_laneq_f32(acc, b3, ar, 3);
        vst1q_f32(fo + r * 4, acc);
    }
#else
    for (int r = 0; r < 4; ++r) {
        const float a0 = fa[r * 4 + 0];
        const float a1 = fa[r * 4 + 1];
        const float a2 = fa[r * 4 + 2];
        const float a3 = fa[r * 4 + 3];
        for (int c = 0; c < 4; ++c) {
            fo[r * 4 + c] = a0 * fb[0 * 4 + c] + a1 * fb[1 * 4 + c] + a2 * fb[2 * 4 + c] + a3 * fb[3 * 4 + c];
        }
    }
#endif
    if (guest_in_bounds(out_va, 64u)) std::memcpy(guest_ptr(mem, out_va), fo, 64u);
    mem_w32(mem, 0x02d13f60u, mem_r32(mem, 0x02d13f60u) + 1u);
    ctx->eax = out_va;
    ctx->esp += 8u;
}
inline void fast_sub_00476c00(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00476c00(ctx, mem);
}

inline void fast_inline_sub_005771e0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t dst = mem_r32(mem, ctx->esp);
    const uint8_t val = mem_r8(mem, ctx->esp + 4u);
    const uint32_t len = mem_r32(mem, ctx->esp + 8u);
    if (len > 0u && guest_in_bounds(dst, len)) {
        std::memset(guest_ptr(mem, dst), val, len);
    }
    ctx->eax = dst;
}
inline void fast_sub_005771e0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_005771e0(ctx, mem);
}

inline void fast_inline_sub_00577960(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t dst = mem_r32(mem, ctx->esp);
    const uint32_t src = mem_r32(mem, ctx->esp + 4u);
    const uint32_t len = mem_r32(mem, ctx->esp + 8u);
    if (len > 0u && guest_in_bounds(dst, len) && guest_in_bounds(src, len)) {
        std::memmove(guest_ptr(mem, dst), guest_ptr(mem, src), len);
    }
    ctx->eax = dst;
}
inline void fast_sub_00577960(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00577960(ctx, mem);
}

inline void fast_inline_sub_00562ef0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    fast_inline_sub_00577960(ctx, mem);
}
inline void fast_sub_00562ef0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00577960(ctx, mem);
}

inline void fast_inline_sub_0055c390(GuestCtx* __restrict ctx, uint8_t* __restrict /*mem*/) {
    ctx->xmm[0].f32[0] = std::powf(ctx->xmm[0].f32[0], ctx->xmm[1].f32[0]);
}
inline void fast_sub_0055c390(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0055c390(ctx, mem);
}

inline void fast_inline_sub_0055cac0(GuestCtx* __restrict ctx, uint8_t* __restrict /*mem*/) {
    const double x = ctx->xmm[0].f64[0];
    ctx->xmm[0].f64[0] = std::sin(x);
    ctx->xmm[1].f64[0] = std::cos(x);
}
inline void fast_sub_0055cac0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0055cac0(ctx, mem);
}

inline void fast_inline_sub_0055ccb0(GuestCtx* __restrict ctx, uint8_t* __restrict /*mem*/) {
    const float x = ctx->xmm[0].f32[0];
    ctx->xmm[0].f32[0] = std::sinf(x);
    ctx->xmm[1].f32[0] = std::cosf(x);
}
inline void fast_sub_0055ccb0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0055ccb0(ctx, mem);
}

inline void fast_inline_sub_0055d200(GuestCtx* __restrict ctx, uint8_t* __restrict /*mem*/) {
    ctx->xmm[0].f32[0] = std::tanf(ctx->xmm[0].f32[0]);
}
inline void fast_sub_0055d200(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0055d200(ctx, mem);
}

inline void fast_inline_sub_0055d4c0(GuestCtx* __restrict ctx, uint8_t* __restrict /*mem*/) {
    ctx->xmm[0].f32[0] = std::acosf(ctx->xmm[0].f32[0]);
}
inline void fast_sub_0055d4c0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0055d4c0(ctx, mem);
}

inline void fast_inline_sub_0055d6f0(GuestCtx* __restrict ctx, uint8_t* __restrict /*mem*/) {
    ctx->xmm[0].f32[0] = std::atanf(ctx->xmm[0].f32[0]);
}
inline void fast_sub_0055d6f0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0055d6f0(ctx, mem);
}

inline void fast_inline_sub_0055d910(GuestCtx* __restrict ctx, uint8_t* __restrict /*mem*/) {
    ctx->xmm[0].f64[0] = std::cos(ctx->xmm[0].f64[0]);
}
inline void fast_sub_0055d910(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0055d910(ctx, mem);
}

inline void fast_inline_sub_0055dae0(GuestCtx* __restrict ctx, uint8_t* __restrict /*mem*/) {
    ctx->xmm[0].f64[0] = std::sin(ctx->xmm[0].f64[0]);
}
inline void fast_sub_0055dae0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0055dae0(ctx, mem);
}

inline void fast_inline_sub_0055ce80(GuestCtx* __restrict ctx, uint8_t* __restrict /*mem*/) {
    ctx->xmm[0].f32[0] = std::sinf(ctx->xmm[0].f32[0]);
}
inline void fast_sub_0055ce80(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0055ce80(ctx, mem);
}

inline void fast_inline_sub_0055d040(GuestCtx* __restrict ctx, uint8_t* __restrict /*mem*/) {
    ctx->xmm[0].f32[0] = std::cosf(ctx->xmm[0].f32[0]);
}
inline void fast_sub_0055d040(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0055d040(ctx, mem);
}

inline void fast_inline_sub_0042da40(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const float r = std::sinf(mem_rf32(mem, ctx->esp));
    ctx->xmm[0].f32[0] = r;
    ctx->fpu_push(static_cast<double>(r));
}
inline void fast_sub_0042da40(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0042da40(ctx, mem);
}

inline void fast_inline_sub_0042da60(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const float r = std::cosf(mem_rf32(mem, ctx->esp));
    ctx->xmm[0].f32[0] = r;
    ctx->fpu_push(static_cast<double>(r));
}
inline void fast_sub_0042da60(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0042da60(ctx, mem);
}

inline void fast_inline_sub_0042d990(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t dst = ctx->ecx;
    const uint32_t count = mem_r32(mem, ctx->esp);
    if (count > 0u) {
        const uint64_t bytes = static_cast<uint64_t>(count) * 16u;
        if (bytes <= GuestArena::kArenaSize && guest_in_bounds(dst, static_cast<uint32_t>(bytes))) {
            std::memset(guest_ptr(mem, dst), 0, static_cast<size_t>(bytes));
        }
    }
    ctx->eax = dst;
    ctx->esp += 4u;
}
inline void fast_sub_0042d990(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_0042d990(ctx, mem);
}

inline void fast_inline_sub_00470c70(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out = mem_r32(mem, ctx->esp);
    const uint32_t src = ctx->ecx;
    float v[3];
    std::memcpy(v, guest_read_ptr(mem, src, 12u), 12u);
    const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    float r[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    if (len != 0.0f) {
        r[0] = v[0] / len;
        r[1] = v[1] / len;
        r[2] = v[2] / len;
        std::memcpy(guest_write_ptr(mem, src, 12u), r, 12u);
    }
    std::memcpy(guest_write_ptr(mem, out, 16u), r, 16u);
    ctx->eax = out;
    ctx->esp += 4u;
}
inline void fast_sub_00470c70(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00470c70(ctx, mem);
}

inline void fast_inline_sub_00471600(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out = mem_r32(mem, ctx->esp);
    const uint32_t p1_va = mem_r32(mem, ctx->esp + 4u);
    const uint32_t p0_va = mem_r32(mem, ctx->esp + 8u);
    const uint32_t p2_va = mem_r32(mem, ctx->esp + 12u);
    float p0[3], p1[3], p2[3];
    std::memcpy(p0, guest_read_ptr(mem, p0_va, 12u), 12u);
    std::memcpy(p1, guest_read_ptr(mem, p1_va, 12u), 12u);
    std::memcpy(p2, guest_read_ptr(mem, p2_va, 12u), 12u);
    const float ux = p1[0] - p0[0], uy = p1[1] - p0[1], uz = p1[2] - p0[2];
    const float vx = p2[0] - p0[0], vy = p2[1] - p0[1], vz = p2[2] - p0[2];
    const float nx = uy * vz - uz * vy;
    const float ny = uz * vx - vz * ux;
    const float nz = ux * vy - uy * vx;
    const float d = -(p0[0] * nx + p0[1] * ny + p0[2] * nz);
    const float r[4] = {nx, ny, nz, d};
    std::memcpy(guest_write_ptr(mem, out, 16u), r, 16u);
    ctx->eax = out;
    std::memcpy(&ctx->edx, &nz, 4u);
    std::memcpy(&ctx->ecx, &d, 4u);
}
inline void fast_sub_00471600(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00471600(ctx, mem);
}

inline void fast_inline_sub_004716e0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t pt_va = mem_r32(mem, ctx->esp);
    const uint32_t pl_va = ctx->ecx;
    float pl[4], pt[3];
    std::memcpy(pl, guest_read_ptr(mem, pl_va, 16u), 16u);
    std::memcpy(pt, guest_read_ptr(mem, pt_va, 12u), 12u);
    const float num = pt[0] * pl[0] + pl[3] + pt[1] * pl[1] + pt[2] * pl[2];
    const float len = std::sqrt(pl[0] * pl[0] + pl[1] * pl[1] + pl[2] * pl[2]);
    const float res = std::fabs(num / len);
    ctx->fpu_push(static_cast<double>(res));
    ctx->eax = pt_va;
    ctx->esp += 4u;
}
inline void fast_sub_004716e0(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_004716e0(ctx, mem);
}

inline void fast_inline_sub_00477a20(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    uint32_t v[4];
    std::memcpy(v, guest_read_ptr(mem, ctx->esp, 16u), 16u);
    std::memcpy(guest_write_ptr(mem, ctx->ecx, 16u), v, 16u);
    ctx->edx = v[2];
    ctx->eax = v[3];
    ctx->esp += 16u;
}
inline void fast_sub_00477a20(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00477a20(ctx, mem);
}

inline void fast_inline_sub_00477a8c(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    const uint32_t out_va = ctx->eax;
    const uint32_t v_va = ctx->edx;
    const uint32_t m_va = ctx->ecx;
    float v[3], m[16], r[4];
    std::memcpy(v, guest_read_ptr(mem, v_va, 12u), 12u);
    std::memcpy(m, guest_read_ptr(mem, m_va, 64u), 64u);
#if defined(__aarch64__)
    float32x4_t acc = vmulq_n_f32(vld1q_f32(m + 0), v[0]);
    acc = vfmaq_n_f32(acc, vld1q_f32(m + 4), v[1]);
    acc = vfmaq_n_f32(acc, vld1q_f32(m + 8), v[2]);
    acc = vaddq_f32(acc, vld1q_f32(m + 12));
    vst1q_f32(r, acc);
#else
    for (int i = 0; i < 4; ++i) {
        r[i] = v[0] * m[i] + v[1] * m[4 + i] + v[2] * m[8 + i] + m[12 + i];
    }
#endif
    const float w = r[3];
    const float o[4] = {r[0] / w, r[1] / w, r[2] / w, w};
    std::memcpy(guest_write_ptr(mem, out_va, 16u), o, 16u);
    std::memcpy(&ctx->edx, &w, 4u);
}
inline void fast_sub_00477a8c(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00477a8c(ctx, mem);
}

inline void fast_inline_sub_00477a80(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->eax = mem_r32(mem, ctx->esp);
    ctx->edx = mem_r32(mem, ctx->esp + 4u);
    ctx->ecx = mem_r32(mem, ctx->esp + 8u);
    fast_inline_sub_00477a8c(ctx, mem);
}
inline void fast_sub_00477a80(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    ctx->esp += 4u;
    fast_inline_sub_00477a80(ctx, mem);
}

// Fast bounding-sphere broadphase skip for sub_00457960 inner loop (L_00457ee0).
inline bool fast_sub_00457960_skip_spheres(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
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
    uint32_t skipped = 0u;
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
    if (skipped > 0u) {
        mem_w32(mem, ctx->ebp - 0x308u, static_cast<uint32_t>(j));
        mem_w32(mem, ctx->ebp - 0x304u, static_cast<uint32_t>(k));
        mem_w32(mem, 0x02d8b778u, mem_r32(mem, 0x02d8b778u) + skipped);
    }
    return j >= tri_cnt;
}

// Fast bounding-sphere broadphase skip for sub_0045c890 inner loop (L_0045cd11).
inline bool fast_sub_0045c890_skip_spheres(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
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
    uint32_t skipped = 0u;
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
    if (skipped > 0u) {
        mem_w32(mem, ctx->ebp - 0x1c8u, static_cast<uint32_t>(j));
        mem_w32(mem, ctx->ebp - 0x19cu, static_cast<uint32_t>(k));
        mem_w32(mem, 0x02d8b778u, mem_r32(mem, 0x02d8b778u) + skipped);
    }
    return j >= tri_cnt;
}

// Fast bounding-sphere broadphase skip for sub_0044c3d0 inner loop (L_0044c7f8).
inline bool fast_sub_0044c3d0_skip_spheres(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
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

    float q[3];
    std::memcpy(q, guest_read_ptr(mem, ctx->ebp - 0x1e8u, 12u), 12u);
    const double q_rad = static_cast<double>(mem_rf32(mem, ctx->ebx + 0xcu));

    const uint8_t* sp = guest_ptr(mem, start_va);
    uint32_t skipped = 0u;
    while (j < tri_cnt) {
        float s[4];
        std::memcpy(s, sp, 16u);
        const float dx = q[0] - s[0];
        const float dy = q[1] - s[1];
        const float dz = q[2] - s[2];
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
    if (skipped > 0u) {
        mem_w32(mem, ctx->ebp - 0x188u, static_cast<uint32_t>(j));
        mem_w32(mem, ctx->ebp - 0x16cu, static_cast<uint32_t>(k));
        mem_w32(mem, 0x02d8b778u, mem_r32(mem, 0x02d8b778u) + skipped);
    }
    return j >= tri_cnt;
}

// Fast ray-vs-bounding-sphere broadphase skip shared by sub_00453d40 (L_004540df) and sub_00454880 (L_00454bc4).
inline bool fast_ray_skip_spheres_common(GuestCtx* __restrict ctx, uint8_t* __restrict mem,
                                         uint32_t p0_ebp_off, uint32_t p1_ebp_off) {
    const uint32_t mesh = mem_r32(mem, ctx->ebp - 0x1a0u);
    const uint32_t idx = mem_r32(mem, ctx->ebp - 0x16cu);
    int32_t t = static_cast<int32_t>(mem_r32(mem, ctx->ebp - 0x168u));
    const uint32_t cnt_arr = mem_r32(mem, mesh + 0x6cu);
    const int32_t idx_cnt = static_cast<int32_t>(mem_r32(mem, cnt_arr + 8u * idx));
    const int32_t num_tris = idx_cnt / 3;
    if (t >= num_tris) return true;

    const uint32_t sph_arr = mem_r32(mem, mesh + 0x70u);
    if (sph_arr == 0u || t < 0) return false;
    const uint32_t sph_base = mem_r32(mem, sph_arr + 8u * idx + 4u);
    const uint64_t rem_tris = static_cast<uint64_t>(static_cast<int64_t>(num_tris) - t);
    const uint64_t sph_bytes = rem_tris * 16u;
    const uint32_t start_va = sph_base + static_cast<uint32_t>(t) * 16u;
    if (sph_bytes == 0u || sph_bytes > GuestArena::kArenaSize ||
        !guest_in_bounds(start_va, static_cast<uint32_t>(sph_bytes))) {
        return false;
    }

    const uint32_t p0_va = mem_r32(mem, ctx->ebp + p0_ebp_off);
    const uint32_t p1_va = mem_r32(mem, ctx->ebp + p1_ebp_off);
    float p0[3], p1[3];
    std::memcpy(p0, guest_read_ptr(mem, p0_va, 12u), 12u);
    std::memcpy(p1, guest_read_ptr(mem, p1_va, 12u), 12u);
    const float lx = p1[0] - p0[0];
    const float ly = p1[1] - p0[1];
    const float lz = p1[2] - p0[2];
    const float len2 = lx * lx + ly * ly + lz * lz;
    if (!(len2 > 0.0f)) return false;

    const uint8_t* sp = guest_ptr(mem, start_va);
    const int32_t t0 = t;
    while (t < num_tris) {
        float s[4];
        std::memcpy(s, sp, 16u);
        const float dot = (s[0] - p0[0]) * lx + (s[1] - p0[1]) * ly + (s[2] - p0[2]) * lz;
        const float u = dot / len2;
        const float rx = (lx * u + p0[0]) - s[0];
        const float ry = (ly * u + p0[1]) - s[1];
        const float rz = (lz * u + p0[2]) - s[2];
        const double dist2 = static_cast<double>(rx * rx + ry * ry + rz * rz);
        const double r = static_cast<double>(s[3]);
        if (!(dist2 > r * r)) {
            break;
        }
        ++t;
        sp += 16;
    }
    if (t != t0) {
        mem_w32(mem, ctx->ebp - 0x168u, static_cast<uint32_t>(t));
    }
    return t >= num_tris;
}

inline bool fast_sub_00453d40_skip_spheres(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    return fast_ray_skip_spheres_common(ctx, mem, 0x14u, 0x18u);
}

inline bool fast_sub_00454880_skip_spheres(GuestCtx* __restrict ctx, uint8_t* __restrict mem) {
    return fast_ray_skip_spheres_common(ctx, mem, 0x10u, 0x14u);
}

} // namespace zweinx::runtime
