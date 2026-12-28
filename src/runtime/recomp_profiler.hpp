#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#ifdef __SWITCH__
#include <switch.h>
#else
#include <chrono>
#endif

namespace zweinx::runtime::prof {

#ifdef ZWEINX_PROFILE_RECOMP

constexpr uint32_t kMaxSlots = 4096u;
constexpr uint32_t kMaxRtEvents = 32u;

struct Slot {
    uint32_t va = 0;
    uint64_t calls = 0;
    uint64_t self_ticks = 0;
    uint64_t incl_ticks = 0;
};

struct RtEvent {
    uint32_t rt_h = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    uint32_t ds_h = 0;
    uint8_t custom_vp = 0;
};

inline bool g_active = false;
inline uint32_t g_sampled_frames = 0;
inline uint32_t g_cur_id = 0xFFFFu;
inline uint64_t g_last_tick = 0;
inline uint64_t g_outer_ticks = 0;
inline Slot g_slots[kMaxSlots]{};

inline std::mutex g_rt_mtx;
inline bool g_rt_capture = false;
inline bool g_rt_captured_ready = false;
inline uint32_t g_rt_count = 0;
inline RtEvent g_rt_events[kMaxRtEvents]{};

inline uint64_t now_ticks() {
#ifdef __SWITCH__
    return armGetSystemTick();
#else
    return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

inline double ticks_to_ms(uint64_t ticks) {
#ifdef __SWITCH__
    return static_cast<double>(armTicksToNs(ticks)) * 1e-6;
#else
    return static_cast<double>(ticks) * 1e-6;
#endif
}

struct ScopeGuard {
    bool active = false;
    uint32_t id = 0xFFFFu;
    uint32_t prev_id = 0xFFFFu;
    uint64_t entry_tick = 0;

    ScopeGuard(uint32_t fn_id, uint32_t fn_va) {
        if (__builtin_expect(!g_active, 1)) return;
        active = true;
        id = fn_id;
        const uint64_t now = now_ticks();
        if (g_cur_id < kMaxSlots) {
            g_slots[g_cur_id].self_ticks += (now - g_last_tick);
        } else {
            g_outer_ticks += (now - g_last_tick);
        }
        prev_id = g_cur_id;
        entry_tick = now;
        g_cur_id = fn_id;
        g_last_tick = now;
        g_slots[fn_id].va = fn_va;
        ++g_slots[fn_id].calls;
    }

    ~ScopeGuard() {
        if (__builtin_expect(!active, 1)) return;
        const uint64_t now = now_ticks();
        g_slots[id].self_ticks += (now - g_last_tick);
        g_slots[id].incl_ticks += (now - entry_tick);
        g_cur_id = prev_id;
        g_last_tick = now;
    }
};

inline void record_rt_switch(uint32_t rt_h, uint32_t w, uint32_t h, uint32_t ds_h, bool custom_vp) {
    std::lock_guard<std::mutex> lk(g_rt_mtx);
    if (!g_rt_capture || g_rt_count >= kMaxRtEvents) return;
    g_rt_events[g_rt_count++] = RtEvent{rt_h, w, h, ds_h, static_cast<uint8_t>(custom_vp ? 1 : 0)};
}

inline void on_frame_end(uint32_t frame_num, uint32_t draws_per_f, bool print_report) {
    if (g_active) {
        const uint64_t now = now_ticks();
        if (g_cur_id < kMaxSlots) {
            g_slots[g_cur_id].self_ticks += (now - g_last_tick);
        } else {
            g_outer_ticks += (now - g_last_tick);
        }
        g_last_tick = now;
        ++g_sampled_frames;
        g_active = false;
    }
    {
        std::lock_guard<std::mutex> lk(g_rt_mtx);
        if (g_rt_capture) {
            g_rt_capture = false;
            g_rt_captured_ready = true;
        }
    }

    if (print_report) {
        if (g_sampled_frames > 0 && draws_per_f >= 100u) {
            static uint32_t order[kMaxSlots];
            uint32_t n = 0;
            for (uint32_t i = 0; i < kMaxSlots; ++i) {
                if (g_slots[i].calls > 0) order[n++] = i;
            }
            std::sort(order, order + n, [](uint32_t a, uint32_t b) {
                return g_slots[a].self_ticks > g_slots[b].self_ticks;
            });
            const double fdiv = static_cast<double>(g_sampled_frames);
            std::printf("[PROF] frame #%u (sampled=%u, outer=%.2fms/f) Top20 self:\n",
                        frame_num, g_sampled_frames, ticks_to_ms(g_outer_ticks) / fdiv);
            const uint32_t limit = std::min(n, 20u);
            for (uint32_t i = 0; i < limit; ++i) {
                const Slot& s = g_slots[order[i]];
                std::printf("  #%02u sub_%08x | self=%6.2fms | incl=%6.2fms | calls=%7.1f/f\n",
                            i + 1u, s.va,
                            ticks_to_ms(s.self_ticks) / fdiv,
                            ticks_to_ms(s.incl_ticks) / fdiv,
                            static_cast<double>(s.calls) / fdiv);
            }
            {
                std::lock_guard<std::mutex> lk(g_rt_mtx);
                if (g_rt_captured_ready && g_rt_count > 0) {
                    std::printf("[PROF-RT] (%u switches):", g_rt_count);
                    for (uint32_t i = 0; i < g_rt_count; ++i) {
                        const RtEvent& e = g_rt_events[i];
                        std::printf(" [%u:rt=%u(%ux%u) ds=%u vp=%u]", i, e.rt_h, e.w, e.h, e.ds_h, e.custom_vp);
                    }
                    std::printf("\n");
                }
            }
            std::fflush(stdout);
        }
        for (auto& s : g_slots) s = Slot{};
        g_sampled_frames = 0;
        g_outer_ticks = 0;
        {
            std::lock_guard<std::mutex> lk(g_rt_mtx);
            g_rt_captured_ready = false;
            g_rt_count = 0;
        }
    }

    if ((frame_num & 15u) == 0u) {
        g_active = true;
        g_cur_id = 0xFFFFu;
        g_last_tick = now_ticks();
        std::lock_guard<std::mutex> lk(g_rt_mtx);
        if (!g_rt_captured_ready) {
            g_rt_capture = true;
            g_rt_count = 0;
        }
    }
}

#define ZWEINX_PROF_SCOPE(fn_id, fn_va) ::zweinx::runtime::prof::ScopeGuard _zprof_guard((fn_id), (fn_va))

#else

inline void record_rt_switch(uint32_t, uint32_t, uint32_t, uint32_t, bool) {}
inline void on_frame_end(uint32_t, uint32_t, bool) {}

#define ZWEINX_PROF_SCOPE(fn_id, fn_va) ((void)0)

#endif

} // namespace zweinx::runtime::prof
