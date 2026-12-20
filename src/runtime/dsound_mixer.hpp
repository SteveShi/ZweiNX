#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace zweinx::runtime {

class DirectSoundMixer {
public:
    DirectSoundMixer();

    uint32_t register_buffer(uint32_t sb_va, const uint8_t* pcm_ptr, uint32_t buf_size,
                             uint32_t sample_rate, uint16_t channels, uint16_t bits,
                             bool is_float = false);
    void unregister_buffer(uint32_t sb_va);
    void set_format(uint32_t sb_va, uint32_t sample_rate, uint16_t channels, uint16_t bits,
                    bool is_float = false);
    void play(uint32_t sb_va, bool looping);
    void stop(uint32_t sb_va);
    void set_position(uint32_t sb_va, uint32_t byte_pos);
    void set_volume(uint32_t sb_va, int32_t dsound_mb);
    void set_pan(uint32_t sb_va, int32_t dsound_pan);
    void set_frequency(uint32_t sb_va, uint32_t hz);
    int32_t get_volume(uint32_t sb_va);
    int32_t get_pan(uint32_t sb_va);
    uint32_t get_frequency(uint32_t sb_va);
    bool is_playing(uint32_t sb_va);
    bool is_playing_slot(uint32_t slot) const {
        return slot < kMaxPlaySlots && slot_playing_[slot].load(std::memory_order_relaxed) != 0u;
    }
    void get_positions(uint32_t sb_va, uint32_t& play_bytes_out, uint32_t& write_bytes_out);

    void mix_interleaved_s16(int16_t* out_lr, uint32_t out_frames, uint32_t out_sample_rate);

    void push_stream_pcm(const int16_t* stereo_s16, uint32_t frames, uint32_t sample_rate);
    void clear_stream_pcm();

private:
    struct Channel {
        uint32_t sb_va = 0;
        const uint8_t* pcm_ptr = nullptr;
        uint32_t buf_size = 0;
        uint32_t sample_rate = 44100;
        uint32_t orig_sample_rate = 44100;
        uint16_t channels = 2;
        uint16_t bits = 16;
        bool is_float = false;
        uint64_t play_pos_fp = 0; // 32.32 fixed-point frame index
        bool playing = false;
        bool looping = false;
        uint32_t play_slot = UINT32_MAX;
        int32_t volume_mb = 0;
        int32_t pan_mb = 0;
        float gain_l = 1.0f;
        float gain_r = 1.0f;
    };

    static constexpr uint32_t kMaxPlaySlots = 1024u;
    static constexpr uint32_t kStreamRingFrames = 131072u; // power of two (~2.73s @ 48 kHz)
    static constexpr uint32_t kStreamRingMask = kStreamRingFrames - 1u;

    Channel* find_channel(uint32_t sb_va);
    static void update_gains(Channel& ch);
    void set_channel_playing(Channel& ch, bool playing);

    std::mutex mu_;
    std::vector<Channel> channels_;
    std::array<std::atomic<uint8_t>, kMaxPlaySlots> slot_playing_{};
    std::vector<uint32_t> free_play_slots_;
    uint32_t next_play_slot_ = 0;
    std::vector<float> mix_buf_;

    // Lock-free SPSC ring buffer for streamed FMV PCM.
    std::vector<int16_t> stream_ring_;
    std::atomic<uint32_t> stream_r_{0};
    std::atomic<uint32_t> stream_w_{0};
    std::atomic<uint32_t> stream_rate_{48000u};
    std::atomic<uint32_t> stream_clear_gen_{0};
    std::atomic<uint32_t> stream_reset_to_{0};
    uint32_t stream_seen_clear_gen_ = 0;
    uint64_t stream_frac_fp_ = 0;
};

} // namespace zweinx::runtime
