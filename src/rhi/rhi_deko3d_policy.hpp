#pragma once

#include <cstdint>

namespace zweinx::rhi {

struct Deko3dSamplerPolicy {
    bool linear_mip = false;
    bool nearest_mip = false;
    float lod_bias = 0.0f;
    float max_anisotropy = 1.0f;
};

inline Deko3dSamplerPolicy compute_deko3d_sampler_policy(bool /*point_filter*/, bool no_mip, bool no_aniso = false) noexcept {
    if (no_mip) {
        return Deko3dSamplerPolicy{false, false, 0.0f, 1.0f};
    }
    if (no_aniso) {
        return Deko3dSamplerPolicy{false, true, 0.0f, 1.0f};
    }
    return Deko3dSamplerPolicy{true, false, 0.0f, 4.0f};
}

// libdeko3d's dkImageLayoutInitialize picks tileH=1 (2 GOBs) for 6..8 block rows (e.g. 32x32 ASTC/BCn),
// while calcLevelOffset shrinks lvl0 to tileH=0 (1 GOB) and under-reports layout.getSize() by 2x.
inline bool should_force_deko3d_one_gob_tile(uint32_t height, bool is_block_4x4, bool render_target) noexcept {
    if (render_target || height == 0u) return false;
    const uint32_t block_h = is_block_4x4 ? ((height + 3u) / 4u) : height;
    return block_h <= 8u;
}

inline bool is_std_mod_pair(int pk) noexcept {
    const int a1 = pk & 15;
    const int a2 = (pk >> 4) & 15;
    return (a1 == 2 && (a2 == 0 || a2 == 1)) || ((a1 == 0 || a1 == 1) && a2 == 2);
}

inline bool is_planar_clip_vs(uint32_t sid) noexcept {
    switch (sid) {
        case 13u: case 15u: case 18u:
        case 36u: case 37u: case 38u: case 42u: case 43u: case 48u: case 49u:
        case 51u: case 53u: case 55u: case 57u: case 59u: case 62u: case 63u: case 68u:
        case 69u: case 70u: case 71u: case 72u:
            return true;
        default:
            return false;
    }
}

inline bool is_vs_alpha_guaranteed_one(uint32_t vs_id, bool v2_alpha_one, const float* vs_consts) noexcept {
    // Fixed-function / UISimple path (vs_id == 0) outputs vColor.a directly from vertex diffuse alpha.
    if (vs_id == 0u) return v2_alpha_one;
    if (vs_id < 100u || !vs_consts) return false;
    const uint32_t sid = vs_id - 100u;
    if (sid == 9u || sid == 20u || sid == 21u) return true; // oD0.w = v0.w = 1.0 unconditionally
    if (sid == 29u) return vs_consts[94u * 4u + 3u] >= 0.996f && vs_consts[95u * 4u + 3u] >= 0.996f;
    if (sid == 40u) return vs_consts[84u * 4u + 3u] >= 0.996f;
    if (!v2_alpha_one) return false;

    switch (sid) {
        case 8u: case 12u: case 16u: case 24u: case 27u: case 28u: case 44u:
            return true;
        case 7u: case 11u: case 14u: case 22u: case 23u: case 25u: case 30u:
        case 31u: case 33u: case 39u: case 41u: case 46u: case 47u: case 50u: case 52u:
        case 56u: case 58u: case 60u: case 61u: case 64u: case 67u:
            return vs_consts[95u * 4u + 3u] >= 0.996f;
        case 17u: case 19u: case 34u: case 35u: case 66u:
            return vs_consts[6u * 4u + 3u] >= 0.996f;
        case 26u: case 32u:
            return vs_consts[83u * 4u + 3u] >= 0.996f;
        case 45u: case 65u:
            return vs_consts[95u * 4u + 1u] >= 0.996f;
        case 10u:
            return vs_consts[7u * 4u + 3u] >= 0.996f;
        case 54u:
            return vs_consts[93u * 4u + 3u] >= 0.996f;
        default:
            return false;
    }
}

struct Deko3dDrawAlphaState {
    uint32_t vs_id = 0;
    uint32_t ps_id = 0;
    int afunc = 0;
    float aref = 0.0f;
    int s0_aop = 0;
    int s0_apk = 0;
    int s1_cop = 0;
    int s1_aop = 0;
    bool depth_write = false;
    bool blend_enabled = false;
    uint32_t blend_src = 0;
    uint32_t blend_dst = 0;
    uint32_t blend_op = 0;
    bool tex0_opaque = false;
    bool tex1_opaque = false;
    bool tex2_opaque = false;
    bool tex3_opaque = false;
    bool v2_alpha_one = false;
    const float* vs_consts = nullptr;
};

inline bool is_output_alpha_guaranteed_one(const Deko3dDrawAlphaState& s) noexcept {
    if (s.ps_id >= 100u) {
        if (s.ps_id >= 102u && s.ps_id <= 106u) return s.v2_alpha_one;
        if (s.ps_id == 100u) {
            return s.v2_alpha_one && s.tex0_opaque && s.tex1_opaque && s.tex2_opaque && s.tex3_opaque;
        }
        return false;
    }
    if (s.vs_id >= 100u && is_planar_clip_vs(s.vs_id - 100u)) return false;
    if (s.s1_cop > 1 && s.s1_aop > 1 && !s.tex1_opaque) return false;
    const bool vs_a1 = is_vs_alpha_guaranteed_one(s.vs_id, s.v2_alpha_one, s.vs_consts);
    if (s.s0_aop <= 1) return vs_a1;
    if (s.s0_aop == 2) {
        const int a1 = s.s0_apk & 15;
        if (a1 == 2) return s.tex0_opaque;
        if (a1 == 0 || a1 == 1) return vs_a1;
        return false;
    }
    if (s.s0_aop == 3) {
        const int a2 = (s.s0_apk >> 4) & 15;
        if (a2 == 2) return s.tex0_opaque;
        if (a2 == 0 || a2 == 1) return vs_a1;
        return false;
    }
    if (s.s0_aop == 4 && is_std_mod_pair(s.s0_apk)) {
        return s.tex0_opaque && vs_a1;
    }
    return false;
}

inline bool classify_deko3d_opaque_draw(const Deko3dDrawAlphaState& s) noexcept {
    if (s.afunc <= 0 || s.afunc >= 8) return true;
    if (s.afunc == 7 && s.aref <= 0.001f) return true;
    // Planar-clip / height-fade shaders rely on alpha test regardless of depth-write or blend state.
    if (s.vs_id >= 100u && is_planar_clip_vs(s.vs_id - 100u)) {
        return false;
    }
    // Only alpha == 0 fragments are exact no-ops under SRCALPHA blend (ADD or REVSUBTRACT with dst=ONE) with depth-write disabled.
    if (s.afunc == 5 && s.aref <= 0.004f && !s.depth_write && s.blend_enabled && s.blend_src == 5u &&
        (((s.blend_dst == 6u || s.blend_dst == 2u) && s.blend_op <= 1u) ||
         (s.blend_dst == 2u && s.blend_op == 3u))) {
        return true;
    }
    if ((s.afunc == 5 || s.afunc == 7) && s.aref <= 0.99f && is_output_alpha_guaranteed_one(s)) {
        return true;
    }
    return false;
}

inline bool classify_deko3d_disable_opaque_blend(const Deko3dDrawAlphaState& s) noexcept {
    if (!s.blend_enabled) return false;
    if (s.blend_src == 2u && s.blend_dst == 1u && s.blend_op <= 1u) {
        return true;
    }
    if (!(s.blend_src == 5u && s.blend_dst == 6u && s.blend_op <= 1u)) {
        return false;
    }
    // When output alpha is mathematically 1.0, SRCALPHA/INVSRCALPHA ADD is an exact identity in all RGBA channels.
    return is_output_alpha_guaranteed_one(s);
}

} // namespace zweinx::rhi
