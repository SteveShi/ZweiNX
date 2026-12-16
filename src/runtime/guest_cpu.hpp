#pragma once

#include "runtime/guest_arena.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <unordered_map>

namespace zweinx::runtime {

union XmmReg {
    float f32[4];
    double f64[2];
    uint32_t u32[4];
    int32_t i32[4];
    uint64_t u64[2];
    int64_t i64[2];
    uint16_t u16[8];
    int16_t i16[8];
    uint8_t u8[16];
    int8_t i8[16];
};

struct GuestCtx {
    uint32_t eax = 0;
    uint32_t ebx = 0;
    uint32_t ecx = 0;
    uint32_t edx = 0;
    uint32_t esi = 0;
    uint32_t edi = 0;
    uint32_t ebp = 0;
    uint32_t esp = 0;

    XmmReg xmm[8]{};

    double st[8]{};
    int st_top = 0;
    uint16_t fpu_sw = 0;
    uint16_t fpu_cw = 0x037f;
    uint32_t mxcsr = 0x1f80u;

    bool zf = false;
    bool sf = false;
    bool cf = false;
    bool of = false;
    bool pf = false;
    bool df = false;

    uint32_t fs_seh = 0xffffffffu;
    uint32_t fs_base = 0x07ef0000u;

    bool halted = false;
    uint32_t exit_code = 0;

    void fpu_push(double v) {
        st_top = (st_top - 1) & 7;
        st[st_top] = v;
    }
    double fpu_pop() {
        const double v = st[st_top];
        st_top = (st_top + 1) & 7;
        return v;
    }
    double& fpu_st(int idx) { return st[(st_top + idx) & 7]; }

    uint32_t read_eflags() const {
        uint32_t f = 0x202u;
        if (cf) f |= (1u << 0);
        if (pf) f |= (1u << 2);
        if (zf) f |= (1u << 6);
        if (sf) f |= (1u << 7);
        if (df) f |= (1u << 10);
        if (of) f |= (1u << 11);
        return f;
    }
    void write_eflags(uint32_t f) {
        cf = (f & (1u << 0)) != 0;
        pf = (f & (1u << 2)) != 0;
        zf = (f & (1u << 6)) != 0;
        sf = (f & (1u << 7)) != 0;
        df = (f & (1u << 10)) != 0;
        of = (f & (1u << 11)) != 0;
    }
};

class HleDispatcher;
using RecompFn = void (*)(GuestCtx*, uint8_t*, HleDispatcher*);

class HleDispatcher {
public:
    virtual ~HleDispatcher() = default;

    virtual void dispatch_import(GuestCtx& ctx, uint32_t iat_va) = 0;
    virtual void dispatch_indirect(GuestCtx& ctx, uint32_t target_va) = 0;

    void register_function(uint32_t va, RecompFn fn) { fn_table_[va] = fn; }
    RecompFn lookup_function(uint32_t va) const {
        auto it = fn_table_.find(va);
        return it != fn_table_.end() ? it->second : nullptr;
    }
    size_t registered_function_count() const { return fn_table_.size(); }

protected:
    std::unordered_map<uint32_t, RecompFn> fn_table_;
};

inline bool guest_in_bounds(uint32_t va, uint32_t len) {
    const uint32_t off = va - GuestArena::kArenaBase;
    return va >= GuestArena::kArenaBase && off <= (GuestArena::kArenaSize - len);
}

inline uint8_t* guest_ptr(uint8_t* mem, uint32_t va) {
    return mem + (va - GuestArena::kArenaBase);
}

inline uint8_t mem_r8(uint8_t* mem, uint32_t va) {
    if (!guest_in_bounds(va, 1)) return 0;
    return *guest_ptr(mem, va);
}
inline void mem_w8(uint8_t* mem, uint32_t va, uint8_t v) {
    if (!guest_in_bounds(va, 1)) return;
    *guest_ptr(mem, va) = v;
}

inline uint16_t mem_r16(uint8_t* mem, uint32_t va) {
    if (!guest_in_bounds(va, 2)) return 0;
    uint16_t v = 0;
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_w16(uint8_t* mem, uint32_t va, uint16_t v) {
    if (!guest_in_bounds(va, 2)) return;
    std::memcpy(guest_ptr(mem, va), &v, sizeof(v));
}

inline uint32_t mem_r32(uint8_t* mem, uint32_t va) {
    if (!guest_in_bounds(va, 4)) return 0;
    uint32_t v = 0;
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_w32(uint8_t* mem, uint32_t va, uint32_t v) {
    if (!guest_in_bounds(va, 4)) return;
    std::memcpy(guest_ptr(mem, va), &v, sizeof(v));
}

inline uint64_t mem_r64(uint8_t* mem, uint32_t va) {
    if (!guest_in_bounds(va, 8)) return 0;
    uint64_t v = 0;
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_w64(uint8_t* mem, uint32_t va, uint64_t v) {
    if (!guest_in_bounds(va, 8)) return;
    std::memcpy(guest_ptr(mem, va), &v, sizeof(v));
}

inline float mem_rf32(uint8_t* mem, uint32_t va) {
    if (!guest_in_bounds(va, 4)) return 0.0f;
    float v = 0.0f;
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_wf32(uint8_t* mem, uint32_t va, float v) {
    if (!guest_in_bounds(va, 4)) return;
    std::memcpy(guest_ptr(mem, va), &v, sizeof(v));
}

inline double mem_rf64(uint8_t* mem, uint32_t va) {
    if (!guest_in_bounds(va, 8)) return 0.0;
    double v = 0.0;
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_wf64(uint8_t* mem, uint32_t va, double v) {
    if (!guest_in_bounds(va, 8)) return;
    std::memcpy(guest_ptr(mem, va), &v, sizeof(v));
}

inline XmmReg mem_rxmm(uint8_t* mem, uint32_t va) {
    XmmReg v{};
    if (!guest_in_bounds(va, 16)) return v;
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_wxmm(uint8_t* mem, uint32_t va, const XmmReg& v) {
    if (!guest_in_bounds(va, 16)) return;
    std::memcpy(guest_ptr(mem, va), &v, sizeof(v));
}

inline void push32(GuestCtx* ctx, uint8_t* mem, uint32_t v) {
    ctx->esp -= 4;
    mem_w32(mem, ctx->esp, v);
}
inline uint32_t pop32(GuestCtx* ctx, uint8_t* mem) {
    const uint32_t v = mem_r32(mem, ctx->esp);
    ctx->esp += 4;
    return v;
}

inline bool parity_even8(uint8_t v) {
    return (std::popcount(v) & 1) == 0;
}

template <typename U>
inline void set_flags_logic(GuestCtx* ctx, U res) {
    constexpr U sign_bit = static_cast<U>(U(1) << (sizeof(U) * 8 - 1));
    ctx->zf = (res == 0);
    ctx->sf = (res & sign_bit) != 0;
    ctx->pf = parity_even8(static_cast<uint8_t>(res));
    ctx->cf = false;
    ctx->of = false;
}

template <typename U>
inline void set_flags_sub(GuestCtx* ctx, U a, U b, U res) {
    constexpr U sign_bit = static_cast<U>(U(1) << (sizeof(U) * 8 - 1));
    ctx->zf = (res == 0);
    ctx->sf = (res & sign_bit) != 0;
    ctx->pf = parity_even8(static_cast<uint8_t>(res));
    ctx->cf = (a < b);
    ctx->of = (((a ^ b) & (a ^ res)) & sign_bit) != 0;
}

template <typename U>
inline void set_flags_add(GuestCtx* ctx, U a, U b, U res) {
    constexpr U sign_bit = static_cast<U>(U(1) << (sizeof(U) * 8 - 1));
    ctx->zf = (res == 0);
    ctx->sf = (res & sign_bit) != 0;
    ctx->pf = parity_even8(static_cast<uint8_t>(res));
    ctx->cf = (res < a);
    ctx->of = (((~(a ^ b)) & (a ^ res)) & sign_bit) != 0;
}

template <typename U>
inline void set_flags_adc(GuestCtx* ctx, U a, U b, bool c_in, U res) {
    constexpr U sign_bit = static_cast<U>(U(1) << (sizeof(U) * 8 - 1));
    const uint64_t wide = uint64_t(a) + uint64_t(b) + (c_in ? 1ull : 0ull);
    ctx->zf = (res == 0);
    ctx->sf = (res & sign_bit) != 0;
    ctx->pf = parity_even8(static_cast<uint8_t>(res));
    ctx->cf = (wide >> (sizeof(U) * 8)) != 0;
    ctx->of = (((~(a ^ b)) & (a ^ res)) & sign_bit) != 0;
}

template <typename U>
inline void set_flags_sbb(GuestCtx* ctx, U a, U b, bool c_in, U res) {
    constexpr U sign_bit = static_cast<U>(U(1) << (sizeof(U) * 8 - 1));
    const uint64_t sub = uint64_t(b) + (c_in ? 1ull : 0ull);
    ctx->zf = (res == 0);
    ctx->sf = (res & sign_bit) != 0;
    ctx->pf = parity_even8(static_cast<uint8_t>(res));
    ctx->cf = uint64_t(a) < sub;
    ctx->of = (((a ^ b) & (a ^ res)) & sign_bit) != 0;
}

inline void set_flags_logic32(GuestCtx* ctx, uint32_t res) { set_flags_logic<uint32_t>(ctx, res); }
inline void set_flags_sub32(GuestCtx* ctx, uint32_t a, uint32_t b, uint32_t res) { set_flags_sub<uint32_t>(ctx, a, b, res); }
inline void set_flags_add32(GuestCtx* ctx, uint32_t a, uint32_t b, uint32_t res) { set_flags_add<uint32_t>(ctx, a, b, res); }

inline void set_flags_fcom(GuestCtx* ctx, double a, double b) {
    if (std::isnan(a) || std::isnan(b)) {
        ctx->zf = true;
        ctx->pf = true;
        ctx->cf = true;
        ctx->fpu_sw = 0x4500;
    } else if (a == b) {
        ctx->zf = true;
        ctx->pf = false;
        ctx->cf = false;
        ctx->fpu_sw = 0x4000;
    } else if (a < b) {
        ctx->zf = false;
        ctx->pf = false;
        ctx->cf = true;
        ctx->fpu_sw = 0x0100;
    } else {
        ctx->zf = false;
        ctx->pf = false;
        ctx->cf = false;
        ctx->fpu_sw = 0x0000;
    }
    ctx->sf = false;
    ctx->of = false;
}

inline uint32_t bsf32(GuestCtx* ctx, uint32_t v) {
    if (v == 0) { ctx->zf = true; return 0; }
    ctx->zf = false;
    return static_cast<uint32_t>(std::countr_zero(v));
}

inline uint32_t bsr32(GuestCtx* ctx, uint32_t v) {
    if (v == 0) { ctx->zf = true; return 0; }
    ctx->zf = false;
    return 31u - static_cast<uint32_t>(std::countl_zero(v));
}

inline uint32_t rol32(uint32_t v, uint32_t c) {
    c &= 31u;
    return c ? ((v << c) | (v >> (32u - c))) : v;
}

inline uint32_t ror32(uint32_t v, uint32_t c) {
    c &= 31u;
    return c ? ((v >> c) | (v << (32u - c))) : v;
}

inline uint32_t shld32(uint32_t dst, uint32_t src, uint32_t c) {
    c &= 31u;
    return c ? ((dst << c) | (src >> (32u - c))) : dst;
}

inline uint32_t shrd32(uint32_t dst, uint32_t src, uint32_t c) {
    c &= 31u;
    return c ? ((dst >> c) | (src << (32u - c))) : dst;
}

inline uint32_t xmm_pmovmskb(const XmmReg& a) {
    uint32_t m = 0;
    for (int i = 0; i < 16; ++i) {
        if (a.u8[i] & 0x80u) m |= (1u << i);
    }
    return m;
}

inline uint32_t xmm_movmskps(const XmmReg& a) {
    uint32_t m = 0;
    for (int i = 0; i < 4; ++i) {
        if (a.u32[i] & 0x80000000u) m |= (1u << i);
    }
    return m;
}

inline XmmReg xmm_psrldq(const XmmReg& a, uint32_t imm) {
    XmmReg r{};
    if (imm < 16u) {
        std::memcpy(r.u8, a.u8 + imm, 16u - imm);
    }
    return r;
}

inline XmmReg xmm_pslldq(const XmmReg& a, uint32_t imm) {
    XmmReg r{};
    if (imm < 16u) {
        std::memcpy(r.u8 + imm, a.u8, 16u - imm);
    }
    return r;
}

inline XmmReg xmm_pshufd(const XmmReg& a, uint32_t imm) {
    XmmReg r{};
    for (int i = 0; i < 4; ++i) {
        r.u32[i] = a.u32[(imm >> (i * 2)) & 3u];
    }
    return r;
}

inline XmmReg xmm_shufps(const XmmReg& a, const XmmReg& b, uint32_t imm) {
    XmmReg r{};
    r.f32[0] = a.f32[(imm >> 0) & 3u];
    r.f32[1] = a.f32[(imm >> 2) & 3u];
    r.f32[2] = b.f32[(imm >> 4) & 3u];
    r.f32[3] = b.f32[(imm >> 6) & 3u];
    return r;
}

inline XmmReg xmm_punpcklbw(const XmmReg& a, const XmmReg& b) {
    XmmReg r{};
    for (int i = 0; i < 8; ++i) { r.u8[2 * i] = a.u8[i]; r.u8[2 * i + 1] = b.u8[i]; }
    return r;
}

inline XmmReg xmm_punpckhbw(const XmmReg& a, const XmmReg& b) {
    XmmReg r{};
    for (int i = 0; i < 8; ++i) { r.u8[2 * i] = a.u8[8 + i]; r.u8[2 * i + 1] = b.u8[8 + i]; }
    return r;
}

inline XmmReg xmm_punpcklwd(const XmmReg& a, const XmmReg& b) {
    XmmReg r{};
    for (int i = 0; i < 4; ++i) { r.u16[2 * i] = a.u16[i]; r.u16[2 * i + 1] = b.u16[i]; }
    return r;
}

inline XmmReg xmm_punpckhwd(const XmmReg& a, const XmmReg& b) {
    XmmReg r{};
    for (int i = 0; i < 4; ++i) { r.u16[2 * i] = a.u16[4 + i]; r.u16[2 * i + 1] = b.u16[4 + i]; }
    return r;
}

inline XmmReg xmm_punpckldq(const XmmReg& a, const XmmReg& b) {
    XmmReg r{};
    r.u32[0] = a.u32[0]; r.u32[1] = b.u32[0]; r.u32[2] = a.u32[1]; r.u32[3] = b.u32[1];
    return r;
}

inline XmmReg xmm_punpckhdq(const XmmReg& a, const XmmReg& b) {
    XmmReg r{};
    r.u32[0] = a.u32[2]; r.u32[1] = b.u32[2]; r.u32[2] = a.u32[3]; r.u32[3] = b.u32[3];
    return r;
}

inline XmmReg xmm_punpcklqdq(const XmmReg& a, const XmmReg& b) {
    XmmReg r{};
    r.u64[0] = a.u64[0]; r.u64[1] = b.u64[0];
    return r;
}

inline XmmReg xmm_punpckhqdq(const XmmReg& a, const XmmReg& b) {
    XmmReg r{};
    r.u64[0] = a.u64[1]; r.u64[1] = b.u64[1];
    return r;
}

inline XmmReg xmm_packuswb(const XmmReg& a, const XmmReg& b) {
    XmmReg r{};
    auto clamp_u8 = [](int16_t v) -> uint8_t { return v < 0 ? 0u : (v > 255 ? 255u : static_cast<uint8_t>(v)); };
    for (int i = 0; i < 8; ++i) { r.u8[i] = clamp_u8(a.i16[i]); r.u8[8 + i] = clamp_u8(b.i16[i]); }
    return r;
}

} // namespace zweinx::runtime
