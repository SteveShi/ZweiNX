#include "runtime/dsound_mixer.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace zweinx::runtime {
namespace {

inline uint32_t frame_bytes_of(uint16_t channels, uint16_t bits) {
    const uint32_t ch = channels ? channels : 2u;
    const uint32_t bp = (bits == 8u) ? 1u : ((bits == 32u) ? 4u : 2u);
    return ch * bp;
}

inline int16_t load_i16(const uint8_t* p) {
    int16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}

inline float read_sample_norm(const uint8_t* pcm, uint32_t frame_idx, uint16_t channels, uint16_t bits,
                              bool is_float, uint32_t ch_idx, uint32_t fb) {
    const uint32_t c = (channels <= 1u) ? 0u : std::min<uint32_t>(ch_idx, channels - 1u);
    const size_t base = static_cast<size_t>(frame_idx) * fb;
    if (bits == 8u) {
        const uint8_t v = pcm[base + c];
        return (static_cast<float>(v) - 128.0f) * (1.0f / 128.0f);
    }
    if (bits == 32u) {
        if (is_float) {
            float f = 0.0f;
            std::memcpy(&f, pcm + base + c * 4u, 4);
            return std::isfinite(f) ? std::clamp(f, -1.0f, 1.0f) : 0.0f;
        }
        int32_t s32 = 0;
        std::memcpy(&s32, pcm + base + c * 4u, 4);
        return static_cast<float>(static_cast<double>(s32) * (1.0 / 2147483648.0));
    }
    return static_cast<float>(load_i16(pcm + base + c * 2u)) * (1.0f / 32768.0f);
}

inline float soft_limit(float x) {
    constexpr float kKnee = 0.85f;
    constexpr float kHead = 1.0f - kKnee;
    constexpr float kInvHead = 1.0f / kHead;
    const float ax = std::fabs(x);
    if (ax <= kKnee) return x;
    const float t = (ax - kKnee) * kInvHead;
    const float y = kKnee + kHead * (t / (1.0f + t));
    return (x < 0.0f) ? -y : y;
}

} // namespace

DirectSoundMixer::DirectSoundMixer() : stream_ring_(static_cast<size_t>(kStreamRingFrames) * 2u, 0) {
    channels_.reserve(64);
    mix_buf_.reserve(4096);
}

DirectSoundMixer::Channel* DirectSoundMixer::find_channel(uint32_t sb_va) {
    for (auto& ch : channels_) {
        if (ch.sb_va == sb_va) return &ch;
    }
    return nullptr;
}

void DirectSoundMixer::update_gains(Channel& ch) {
    const int32_t vmb = std::clamp(ch.volume_mb, -10000, 0);
    const float base = (vmb <= -9999) ? 0.0f : std::pow(10.0f, static_cast<float>(vmb) / 2000.0f);
    const int32_t pmb = std::clamp(ch.pan_mb, -10000, 10000);
    float l = base;
    float r = base;
    if (pmb > 0) {
        l *= std::pow(10.0f, -static_cast<float>(pmb) / 2000.0f);
    } else if (pmb < 0) {
        r *= std::pow(10.0f, static_cast<float>(pmb) / 2000.0f);
    }
    ch.gain_l = l;
    ch.gain_r = r;
}

void DirectSoundMixer::set_channel_playing(Channel& ch, bool playing) {
    ch.playing = playing;
    if (ch.play_slot < kMaxPlaySlots) {
        slot_playing_[ch.play_slot].store(playing ? 1u : 0u, std::memory_order_relaxed);
    }
}

uint32_t DirectSoundMixer::register_buffer(uint32_t sb_va, const uint8_t* pcm_ptr, uint32_t buf_size,
                                           uint32_t sample_rate, uint16_t channels, uint16_t bits, bool is_float) {
    if (!pcm_ptr || buf_size == 0) return UINT32_MAX;
    std::lock_guard<std::mutex> lk(mu_);
    Channel ch{};
    ch.sb_va = sb_va;
    ch.pcm_ptr = pcm_ptr;
    ch.buf_size = buf_size;
    ch.sample_rate = sample_rate ? sample_rate : 44100u;
    ch.orig_sample_rate = ch.sample_rate;
    ch.channels = channels ? channels : 2u;
    ch.bits = (bits == 8u || bits == 16u || bits == 32u) ? bits : 16u;
    ch.is_float = is_float && (ch.bits == 32u);
    update_gains(ch);
    if (Channel* existing = find_channel(sb_va)) {
        ch.play_slot = existing->play_slot;
        *existing = ch;
        set_channel_playing(*existing, false);
        return existing->play_slot;
    }
    if (!free_play_slots_.empty()) {
        ch.play_slot = free_play_slots_.back();
        free_play_slots_.pop_back();
    } else if (next_play_slot_ < kMaxPlaySlots) {
        ch.play_slot = next_play_slot_++;
    }
    if (ch.play_slot < kMaxPlaySlots) {
        slot_playing_[ch.play_slot].store(0u, std::memory_order_relaxed);
    }
    channels_.push_back(ch);
    return ch.play_slot;
}

void DirectSoundMixer::unregister_buffer(uint32_t sb_va) {
    std::lock_guard<std::mutex> lk(mu_);
    for (size_t i = 0; i < channels_.size(); ++i) {
        if (channels_[i].sb_va == sb_va) {
            const uint32_t slot = channels_[i].play_slot;
            if (slot < kMaxPlaySlots) {
                slot_playing_[slot].store(0u, std::memory_order_relaxed);
                free_play_slots_.push_back(slot);
            }
            channels_[i] = channels_.back();
            channels_.pop_back();
            return;
        }
    }
}

void DirectSoundMixer::set_format(uint32_t sb_va, uint32_t sample_rate, uint16_t channels, uint16_t bits, bool is_float) {
    std::lock_guard<std::mutex> lk(mu_);
    Channel* ch = find_channel(sb_va);
    if (!ch) return;
    if (sample_rate > 0) {
        ch->sample_rate = sample_rate;
        ch->orig_sample_rate = sample_rate;
    }
    if (channels > 0) ch->channels = channels;
    if (bits == 8u || bits == 16u || bits == 32u) {
        ch->bits = bits;
        ch->is_float = is_float && (bits == 32u);
    }
}

void DirectSoundMixer::play(uint32_t sb_va, bool looping) {
    std::lock_guard<std::mutex> lk(mu_);
    Channel* ch = find_channel(sb_va);
    if (!ch) return;
    ch->looping = looping;
    set_channel_playing(*ch, true);
}

void DirectSoundMixer::stop(uint32_t sb_va) {
    std::lock_guard<std::mutex> lk(mu_);
    Channel* ch = find_channel(sb_va);
    if (!ch) return;
    set_channel_playing(*ch, false);
}

void DirectSoundMixer::set_position(uint32_t sb_va, uint32_t byte_pos) {
    std::lock_guard<std::mutex> lk(mu_);
    Channel* ch = find_channel(sb_va);
    if (!ch || ch->buf_size == 0) return;
    const uint32_t fb = frame_bytes_of(ch->channels, ch->bits);
    const uint32_t total_frames = std::max(ch->buf_size / fb, 1u);
    ch->play_pos_fp = static_cast<uint64_t>((byte_pos / fb) % total_frames) << 32;
}

void DirectSoundMixer::set_volume(uint32_t sb_va, int32_t dsound_mb) {
    std::lock_guard<std::mutex> lk(mu_);
    Channel* ch = find_channel(sb_va);
    if (!ch) return;
    ch->volume_mb = dsound_mb;
    update_gains(*ch);
}

void DirectSoundMixer::set_pan(uint32_t sb_va, int32_t dsound_pan) {
    std::lock_guard<std::mutex> lk(mu_);
    Channel* ch = find_channel(sb_va);
    if (!ch) return;
    ch->pan_mb = dsound_pan;
    update_gains(*ch);
}

void DirectSoundMixer::set_frequency(uint32_t sb_va, uint32_t hz) {
    std::lock_guard<std::mutex> lk(mu_);
    Channel* ch = find_channel(sb_va);
    if (!ch) return;
    if (hz == 0) {
        ch->sample_rate = ch->orig_sample_rate;
        return;
    }
    ch->sample_rate = std::clamp(hz, 4000u, 192000u);
}

int32_t DirectSoundMixer::get_volume(uint32_t sb_va) {
    std::lock_guard<std::mutex> lk(mu_);
    const Channel* ch = find_channel(sb_va);
    return ch ? ch->volume_mb : 0;
}

int32_t DirectSoundMixer::get_pan(uint32_t sb_va) {
    std::lock_guard<std::mutex> lk(mu_);
    const Channel* ch = find_channel(sb_va);
    return ch ? ch->pan_mb : 0;
}

uint32_t DirectSoundMixer::get_frequency(uint32_t sb_va) {
    std::lock_guard<std::mutex> lk(mu_);
    const Channel* ch = find_channel(sb_va);
    return ch ? ch->sample_rate : 44100u;
}

bool DirectSoundMixer::is_playing(uint32_t sb_va) {
    std::lock_guard<std::mutex> lk(mu_);
    const Channel* ch = find_channel(sb_va);
    return ch && ch->playing;
}

void DirectSoundMixer::get_positions(uint32_t sb_va, uint32_t& play_bytes_out, uint32_t& write_bytes_out) {
    std::lock_guard<std::mutex> lk(mu_);
    const Channel* ch = find_channel(sb_va);
    if (!ch || ch->buf_size == 0) {
        play_bytes_out = 0;
        write_bytes_out = 0;
        return;
    }
    const uint32_t fb = frame_bytes_of(ch->channels, ch->bits);
    const uint32_t total_frames = std::max(ch->buf_size / fb, 1u);
    const uint32_t pframe = static_cast<uint32_t>(ch->play_pos_fp >> 32) % total_frames;
    play_bytes_out = pframe * fb;
    const uint32_t lead = std::min<uint32_t>(ch->buf_size / 8u, 4096u);
    write_bytes_out = (play_bytes_out + lead) % ch->buf_size;
}

void DirectSoundMixer::mix_interleaved_s16(int16_t* out_lr, uint32_t out_frames, uint32_t out_sample_rate) {
    if (!out_lr || out_frames == 0 || out_sample_rate == 0) return;

    const size_t mix_samples = static_cast<size_t>(out_frames) * 2u;
    if (mix_buf_.size() < mix_samples) mix_buf_.resize(mix_samples);
    float* mix = mix_buf_.data();
    std::fill_n(mix, mix_samples, 0.0f);

    constexpr float kInv32768 = 1.0f / 32768.0f;
    constexpr float kInvFrac = 1.0f / 4294967296.0f;

    {
        std::lock_guard<std::mutex> lk(mu_);
        for (Channel& ch : channels_) {
            if (!ch.playing || !ch.pcm_ptr || ch.buf_size == 0) continue;
            const uint32_t fb = frame_bytes_of(ch.channels, ch.bits);
            const uint32_t total_frames = ch.buf_size / fb;
            if (total_frames == 0) continue;

            const uint64_t total_fp = static_cast<uint64_t>(total_frames) << 32;
            const uint64_t step_fp = std::max<uint64_t>(
                1ull, (static_cast<uint64_t>(ch.sample_rate) << 32) / out_sample_rate);
            uint64_t pos_fp = ch.play_pos_fp;
            if (pos_fp >= total_fp) pos_fp %= total_fp;

            const uint8_t* pcm = ch.pcm_ptr;
            const bool looping = ch.looping;
            const float gl = ch.gain_l;
            const float gr = ch.gain_r;

            if (ch.bits == 16u && ch.channels == 2u) {
                const float gls = gl * kInv32768;
                const float grs = gr * kInv32768;
                for (uint32_t i = 0; i < out_frames; ++i) {
                    const uint32_t i0 = static_cast<uint32_t>(pos_fp >> 32);
                    const uint32_t i1 = (i0 + 1u < total_frames) ? (i0 + 1u) : (looping ? 0u : i0);
                    const float frac = static_cast<float>(static_cast<uint32_t>(pos_fp)) * kInvFrac;
                    const uint8_t* p0 = pcm + static_cast<size_t>(i0) * 4u;
                    const uint8_t* p1 = pcm + static_cast<size_t>(i1) * 4u;
                    const float s0_l = static_cast<float>(load_i16(p0));
                    const float s0_r = static_cast<float>(load_i16(p0 + 2u));
                    const float s1_l = static_cast<float>(load_i16(p1));
                    const float s1_r = static_cast<float>(load_i16(p1 + 2u));
                    mix[i * 2u + 0u] += (s0_l + (s1_l - s0_l) * frac) * gls;
                    mix[i * 2u + 1u] += (s0_r + (s1_r - s0_r) * frac) * grs;

                    pos_fp += step_fp;
                    if (pos_fp >= total_fp) {
                        if (looping) {
                            pos_fp %= total_fp;
                        } else {
                            pos_fp = 0;
                            set_channel_playing(ch, false);
                            break;
                        }
                    }
                }
            } else if (ch.bits == 16u && ch.channels == 1u) {
                const float gls = gl * kInv32768;
                const float grs = gr * kInv32768;
                for (uint32_t i = 0; i < out_frames; ++i) {
                    const uint32_t i0 = static_cast<uint32_t>(pos_fp >> 32);
                    const uint32_t i1 = (i0 + 1u < total_frames) ? (i0 + 1u) : (looping ? 0u : i0);
                    const float frac = static_cast<float>(static_cast<uint32_t>(pos_fp)) * kInvFrac;
                    const float s0 = static_cast<float>(load_i16(pcm + static_cast<size_t>(i0) * 2u));
                    const float s1 = static_cast<float>(load_i16(pcm + static_cast<size_t>(i1) * 2u));
                    const float sm = s0 + (s1 - s0) * frac;
                    mix[i * 2u + 0u] += sm * gls;
                    mix[i * 2u + 1u] += sm * grs;

                    pos_fp += step_fp;
                    if (pos_fp >= total_fp) {
                        if (looping) {
                            pos_fp %= total_fp;
                        } else {
                            pos_fp = 0;
                            set_channel_playing(ch, false);
                            break;
                        }
                    }
                }
            } else {
                const uint16_t nch = ch.channels;
                const uint16_t bits = ch.bits;
                const bool is_flt = ch.is_float;
                for (uint32_t i = 0; i < out_frames; ++i) {
                    const uint32_t i0 = static_cast<uint32_t>(pos_fp >> 32);
                    const uint32_t i1 = (i0 + 1u < total_frames) ? (i0 + 1u) : (looping ? 0u : i0);
                    const float frac = static_cast<float>(static_cast<uint32_t>(pos_fp)) * kInvFrac;
                    const float s0_l = read_sample_norm(pcm, i0, nch, bits, is_flt, 0, fb);
                    const float s1_l = read_sample_norm(pcm, i1, nch, bits, is_flt, 0, fb);
                    const float sl = s0_l + (s1_l - s0_l) * frac;
                    float sr = sl;
                    if (nch >= 2u) {
                        const float s0_r = read_sample_norm(pcm, i0, nch, bits, is_flt, 1, fb);
                        const float s1_r = read_sample_norm(pcm, i1, nch, bits, is_flt, 1, fb);
                        sr = s0_r + (s1_r - s0_r) * frac;
                    }
                    mix[i * 2u + 0u] += sl * gl;
                    mix[i * 2u + 1u] += sr * gr;

                    pos_fp += step_fp;
                    if (pos_fp >= total_fp) {
                        if (looping) {
                            pos_fp %= total_fp;
                        } else {
                            pos_fp = 0;
                            set_channel_playing(ch, false);
                            break;
                        }
                    }
                }
            }
            ch.play_pos_fp = pos_fp;
        }
    }

    // Mix lock-free SPSC FMV stream ring outside mu_.
    {
        const uint32_t cgen = stream_clear_gen_.load(std::memory_order_acquire);
        uint32_t r = stream_r_.load(std::memory_order_relaxed);
        const uint32_t w = stream_w_.load(std::memory_order_acquire);
        if (cgen != stream_seen_clear_gen_) {
            const uint32_t target = stream_reset_to_.load(std::memory_order_relaxed);
            if (static_cast<uint32_t>(target - r) <= static_cast<uint32_t>(w - r)) {
                r = target;
            } else {
                r = w;
            }
            stream_frac_fp_ = 0;
            stream_seen_clear_gen_ = cgen;
        }
        uint32_t avail = w - r;
        if (avail > 0u) {
            const uint32_t srate = stream_rate_.load(std::memory_order_relaxed);
            const uint64_t step_fp = std::max<uint64_t>(
                1ull, (static_cast<uint64_t>(srate ? srate : 48000u) << 32) / out_sample_rate);
            uint64_t frac_fp = stream_frac_fp_;
            for (uint32_t i = 0; i < out_frames && avail > 0u; ++i) {
                const uint32_t slot = (r & kStreamRingMask) * 2u;
                mix[i * 2u + 0u] += static_cast<float>(stream_ring_[slot + 0u]) * kInv32768;
                mix[i * 2u + 1u] += static_cast<float>(stream_ring_[slot + 1u]) * kInv32768;
                frac_fp += step_fp;
                const uint32_t adv = static_cast<uint32_t>(frac_fp >> 32);
                if (adv > 0u) {
                    const uint32_t take = std::min(adv, avail);
                    r += take;
                    avail -= take;
                    frac_fp &= 0xffffffffull;
                }
            }
            stream_frac_fp_ = frac_fp;
        }
        stream_r_.store(r, std::memory_order_release);
    }

    for (size_t i = 0; i < mix_samples; ++i) {
        const float y = soft_limit(mix[i]);
        out_lr[i] = static_cast<int16_t>(std::clamp(y, -1.0f, 1.0f) * 32767.0f);
    }
}

void DirectSoundMixer::push_stream_pcm(const int16_t* stereo_s16, uint32_t frames, uint32_t sample_rate) {
    if (!stereo_s16 || frames == 0) return;
    if (sample_rate > 0) stream_rate_.store(sample_rate, std::memory_order_relaxed);

    const uint32_t w = stream_w_.load(std::memory_order_relaxed);
    const uint32_t r = stream_r_.load(std::memory_order_acquire);
    const uint32_t used = w - r;
    const uint32_t free_frames = (used < kStreamRingFrames) ? (kStreamRingFrames - used) : 0u;
    const uint32_t to_write = std::min(frames, free_frames);
    if (to_write == 0u) return;

    const uint32_t idx = w & kStreamRingMask;
    const uint32_t first = std::min(to_write, kStreamRingFrames - idx);
    std::memcpy(stream_ring_.data() + static_cast<size_t>(idx) * 2u,
                stereo_s16, static_cast<size_t>(first) * 2u * sizeof(int16_t));
    if (to_write > first) {
        std::memcpy(stream_ring_.data(),
                    stereo_s16 + static_cast<size_t>(first) * 2u,
                    static_cast<size_t>(to_write - first) * 2u * sizeof(int16_t));
    }
    stream_w_.store(w + to_write, std::memory_order_release);
}

void DirectSoundMixer::clear_stream_pcm() {
    const uint32_t w = stream_w_.load(std::memory_order_relaxed);
    stream_reset_to_.store(w, std::memory_order_relaxed);
    stream_clear_gen_.fetch_add(1u, std::memory_order_release);
}

} // namespace zweinx::runtime
