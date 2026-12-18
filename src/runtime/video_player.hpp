#pragma once

#include "runtime/dsound_mixer.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

struct AVFormatContext;
struct AVIOContext;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;
struct SwrContext;

namespace zweinx::runtime {

class VideoPlayer {
public:
    VideoPlayer() = default;
    ~VideoPlayer();

    VideoPlayer(const VideoPlayer&) = delete;
    VideoPlayer& operator=(const VideoPlayer&) = delete;

    bool open(const std::string& path, bool enable_audio, DirectSoundMixer* mixer);
    void close();

    void start(bool virtual_clock);
    void stop();

    // Advances decoding up to the current playback timestamp. Returns false on EOF/stopped.
    bool advance(uint8_t* dst_rgb565, uint32_t dst_pitch, bool virtual_clock);

    bool is_open() const { return fmt_ctx_ != nullptr; }
    bool is_playing() const { return playing_ && !eof_; }
    bool is_eof() const { return eof_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    double fps() const { return fps_; }

private:
    bool decode_next_video_frame(uint8_t* dst_rgb565, uint32_t dst_pitch);
    void decode_audio_packet(AVPacket* pkt);

    std::FILE* fp_ = nullptr;
    AVIOContext* avio_ctx_ = nullptr;
    AVFormatContext* fmt_ctx_ = nullptr;
    AVCodecContext* vdec_ctx_ = nullptr;
    AVCodecContext* adec_ctx_ = nullptr;
    SwsContext* sws_ctx_ = nullptr;
    SwrContext* swr_ctx_ = nullptr;
    AVFrame* vframe_ = nullptr;
    AVFrame* aframe_ = nullptr;
    AVPacket* pkt_ = nullptr;
    DirectSoundMixer* mixer_ = nullptr;

    int video_stream_idx_ = -1;
    int audio_stream_idx_ = -1;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    double fps_ = 60.0;
    double v_time_base_ = 1.0 / 60.0;
    double first_pts_sec_ = -1.0;
    double current_pts_sec_ = -1.0;
    double virtual_elapsed_sec_ = 0.0;
    uint64_t decoded_frames_ = 0;
    bool playing_ = false;
    bool eof_ = false;
    bool has_first_frame_ = false;
    std::chrono::steady_clock::time_point start_time_{};
    std::vector<int16_t> audio_scratch_;
    std::vector<uint8_t> first_frame_rgb565_;
};

} // namespace zweinx::runtime
