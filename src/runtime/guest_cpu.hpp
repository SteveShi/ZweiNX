#pragma once

#include "runtime/guest_arena.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <unordered_map>

namespace zweinx::runtime {

union XmmReg {
    float f32[4];
    double f64[2];
    uint32_t u32[4];
    int32_t i32[4];
    uint64_t u64[2];
    uint8_t u8[16];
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

    bool zf = false;
    bool sf = false;
    bool cf = false;
    bool of = false;
    bool df = false;

    uint32_t fs_seh = 0;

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

inline uint8_t* guest_ptr(uint8_t* mem, uint32_t va) {
    return mem + (va - GuestArena::kArenaBase);
}

inline uint8_t mem_r8(uint8_t* mem, uint32_t va) {
    return *guest_ptr(mem, va);
}
inline void mem_w8(uint8_t* mem, uint32_t va, uint8_t v) {
    *guest_ptr(mem, va) = v;
}

inline uint16_t mem_r16(uint8_t* mem, uint32_t va) {
    uint16_t v = 0;
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_w16(uint8_t* mem, uint32_t va, uint16_t v) {
    std::memcpy(guest_ptr(mem, va), &v, sizeof(v));
}

inline uint32_t mem_r32(uint8_t* mem, uint32_t va) {
    uint32_t v = 0;
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_w32(uint8_t* mem, uint32_t va, uint32_t v) {
    std::memcpy(guest_ptr(mem, va), &v, sizeof(v));
}

inline uint64_t mem_r64(uint8_t* mem, uint32_t va) {
    uint64_t v = 0;
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_w64(uint8_t* mem, uint32_t va, uint64_t v) {
    std::memcpy(guest_ptr(mem, va), &v, sizeof(v));
}

inline float mem_rf32(uint8_t* mem, uint32_t va) {
    float v = 0.0f;
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_wf32(uint8_t* mem, uint32_t va, float v) {
    std::memcpy(guest_ptr(mem, va), &v, sizeof(v));
}

inline double mem_rf64(uint8_t* mem, uint32_t va) {
    double v = 0.0;
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_wf64(uint8_t* mem, uint32_t va, double v) {
    std::memcpy(guest_ptr(mem, va), &v, sizeof(v));
}

inline XmmReg mem_rxmm(uint8_t* mem, uint32_t va) {
    XmmReg v{};
    std::memcpy(&v, guest_ptr(mem, va), sizeof(v));
    return v;
}
inline void mem_wxmm(uint8_t* mem, uint32_t va, const XmmReg& v) {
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

inline void set_flags_logic32(GuestCtx* ctx, uint32_t res) {
    ctx->zf = (res == 0);
    ctx->sf = (res & 0x80000000u) != 0;
    ctx->cf = false;
    ctx->of = false;
}

inline void set_flags_sub32(GuestCtx* ctx, uint32_t a, uint32_t b, uint32_t res) {
    ctx->zf = (res == 0);
    ctx->sf = (res & 0x80000000u) != 0;
    ctx->cf = (a < b);
    ctx->of = (((a ^ b) & (a ^ res)) & 0x80000000u) != 0;
}

inline void set_flags_add32(GuestCtx* ctx, uint32_t a, uint32_t b, uint32_t res) {
    ctx->zf = (res == 0);
    ctx->sf = (res & 0x80000000u) != 0;
    ctx->cf = (res < a);
    ctx->of = (((~(a ^ b)) & (a ^ res)) & 0x80000000u) != 0;
}

inline void set_flags_fcom(GuestCtx* ctx, double a, double b) {
    if (std::isnan(a) || std::isnan(b)) {
        ctx->zf = true;
        ctx->cf = true;
        ctx->fpu_sw = 0x4500;
    } else if (a == b) {
        ctx->zf = true;
        ctx->cf = false;
        ctx->fpu_sw = 0x4000;
    } else if (a < b) {
        ctx->zf = false;
        ctx->cf = true;
        ctx->fpu_sw = 0x0100;
    } else {
        ctx->zf = false;
        ctx->cf = false;
        ctx->fpu_sw = 0x0000;
    }
    ctx->sf = false;
    ctx->of = false;
}

} // namespace zweinx::runtime
