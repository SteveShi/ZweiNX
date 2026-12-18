#include "runtime/video_player.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace zweinx::runtime {
namespace {

int avio_file_read(void* opaque, uint8_t* buf, int buf_size) {
    auto* fp = static_cast<std::FILE*>(opaque);
    if (!fp || buf_size <= 0) return AVERROR_EOF;
    const size_t n = std::fread(buf, 1, static_cast<size_t>(buf_size), fp);
    return n > 0 ? static_cast<int>(n) : AVERROR_EOF;
}

inline int file_seek64(std::FILE* fp, int64_t offset, int whence) {
#if defined(__NEWLIB__)
    static_assert(sizeof(long) >= 8, "64-bit long required for large file seek on newlib");
    return std::fseek(fp, static_cast<long>(offset), whence);
#else
    return ::fseeko(fp, static_cast<off_t>(offset), whence);
#endif
}

inline int64_t file_tell64(std::FILE* fp) {
#if defined(__NEWLIB__)
    static_assert(sizeof(long) >= 8, "64-bit long required for large file tell on newlib");
    return static_cast<int64_t>(std::ftell(fp));
#else
    return static_cast<int64_t>(::ftello(fp));
#endif
}

int64_t avio_file_seek(void* opaque, int64_t offset, int whence) {
    auto* fp = static_cast<std::FILE*>(opaque);
    if (!fp) return -1;
    if (whence == AVSEEK_SIZE) {
        const int64_t cur = file_tell64(fp);
        if (file_seek64(fp, 0, SEEK_END) != 0) return -1;
        const int64_t end = file_tell64(fp);
        if (cur >= 0) file_seek64(fp, cur, SEEK_SET);
        return end;
    }
    const int origin = whence & ~AVSEEK_FORCE;
    if (origin != SEEK_SET && origin != SEEK_CUR && origin != SEEK_END) return -1;
    if (file_seek64(fp, offset, origin) != 0) return -1;
    return file_tell64(fp);
}

} // namespace

VideoPlayer::~VideoPlayer() {
    close();
}

void VideoPlayer::close() {
    stop();
    if (pkt_) av_packet_free(&pkt_);
    if (vframe_) av_frame_free(&vframe_);
    if (aframe_) av_frame_free(&aframe_);
    if (sws_ctx_) {
        sws_freeContext(sws_ctx_);
        sws_ctx_ = nullptr;
    }
    if (swr_ctx_) swr_free(&swr_ctx_);
    if (vdec_ctx_) avcodec_free_context(&vdec_ctx_);
    if (adec_ctx_) avcodec_free_context(&adec_ctx_);
    if (fmt_ctx_) avformat_close_input(&fmt_ctx_);
    if (avio_ctx_) {
        av_freep(&avio_ctx_->buffer);
        avio_context_free(&avio_ctx_);
    }
    if (fp_) {
        std::fclose(fp_);
        fp_ = nullptr;
    }
    video_stream_idx_ = -1;
    audio_stream_idx_ = -1;
    width_ = 0;
    height_ = 0;
    first_pts_sec_ = -1.0;
    current_pts_sec_ = -1.0;
    virtual_elapsed_sec_ = 0.0;
    decoded_frames_ = 0;
    eof_ = false;
    has_first_frame_ = false;
    first_frame_rgb565_.clear();
}

bool VideoPlayer::open(const std::string& path, bool enable_audio, DirectSoundMixer* mixer) {
    close();
    mixer_ = mixer;

    fp_ = std::fopen(path.c_str(), "rb");
    if (!fp_) {
        std::printf("[VideoPlayer ERR] fopen failed: %s\n", path.c_str());
        std::fflush(stdout);
        return false;
    }
    constexpr int kAvioBufSize = 32768;
    auto* avio_buf = static_cast<uint8_t*>(av_malloc(kAvioBufSize));
    if (!avio_buf) {
        close();
        return false;
    }
    avio_ctx_ = avio_alloc_context(avio_buf, kAvioBufSize, 0, fp_, &avio_file_read, nullptr, &avio_file_seek);
    if (!avio_ctx_) {
        av_free(avio_buf);
        close();
        return false;
    }
    fmt_ctx_ = avformat_alloc_context();
    if (!fmt_ctx_) {
        close();
        return false;
    }
    fmt_ctx_->pb = avio_ctx_;
    fmt_ctx_->flags |= AVFMT_FLAG_CUSTOM_IO;

    // Pass nullptr URL so FFmpeg probes bytes via stdio AVIOContext instead of parsing sdmc:/romfs: as protocols.
    int av_err = avformat_open_input(&fmt_ctx_, nullptr, nullptr, nullptr);
    if (av_err < 0) {
        char ebuf[128]{};
        av_strerror(av_err, ebuf, sizeof(ebuf));
        std::printf("[VideoPlayer ERR] avformat_open_input(%s) failed: %s (%d)\n", path.c_str(), ebuf, av_err);
        std::fflush(stdout);
        close();
        return false;
    }
    av_err = avformat_find_stream_info(fmt_ctx_, nullptr);
    if (av_err < 0) {
        char ebuf[128]{};
        av_strerror(av_err, ebuf, sizeof(ebuf));
        std::printf("[VideoPlayer ERR] avformat_find_stream_info(%s) failed: %s (%d)\n", path.c_str(), ebuf, av_err);
        std::fflush(stdout);
        close();
        return false;
    }

    for (unsigned i = 0; i < fmt_ctx_->nb_streams; ++i) {
        const AVMediaType t = fmt_ctx_->streams[i]->codecpar->codec_type;
        if (t == AVMEDIA_TYPE_VIDEO && video_stream_idx_ < 0) video_stream_idx_ = static_cast<int>(i);
        else if (t == AVMEDIA_TYPE_AUDIO && audio_stream_idx_ < 0 && enable_audio) audio_stream_idx_ = static_cast<int>(i);
    }
    if (video_stream_idx_ < 0) {
        close();
        return false;
    }

    AVStream* vs = fmt_ctx_->streams[video_stream_idx_];
    const AVCodec* vcodec = avcodec_find_decoder(vs->codecpar->codec_id);
    if (!vcodec) {
        close();
        return false;
    }
    vdec_ctx_ = avcodec_alloc_context3(vcodec);
    if (!vdec_ctx_ || avcodec_parameters_to_context(vdec_ctx_, vs->codecpar) < 0 ||
        avcodec_open2(vdec_ctx_, vcodec, nullptr) < 0) {
        close();
        return false;
    }

    width_ = static_cast<uint32_t>(std::max(vdec_ctx_->width, 1));
    height_ = static_cast<uint32_t>(std::max(vdec_ctx_->height, 1));
    v_time_base_ = (vs->time_base.den > 0) ? av_q2d(vs->time_base) : (1.0 / 60.0);
    AVRational fr = av_guess_frame_rate(fmt_ctx_, vs, nullptr);
    fps_ = (fr.num > 0 && fr.den > 0) ? av_q2d(fr) : 60.0;
    if (fps_ < 10.0 || fps_ > 120.0) fps_ = 60.0;

    sws_ctx_ = sws_getContext(static_cast<int>(width_), static_cast<int>(height_), vdec_ctx_->pix_fmt,
                              static_cast<int>(width_), static_cast<int>(height_), AV_PIX_FMT_RGB565LE,
                              SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws_ctx_) {
        close();
        return false;
    }

    if (audio_stream_idx_ >= 0 && mixer_) {
        AVStream* as = fmt_ctx_->streams[audio_stream_idx_];
        const AVCodec* acodec = avcodec_find_decoder(as->codecpar->codec_id);
        if (acodec) {
            adec_ctx_ = avcodec_alloc_context3(acodec);
            if (adec_ctx_ && avcodec_parameters_to_context(adec_ctx_, as->codecpar) >= 0 &&
                avcodec_open2(adec_ctx_, acodec, nullptr) >= 0) {
                AVChannelLayout out_layout{};
                av_channel_layout_default(&out_layout, 2);
                AVChannelLayout in_layout{};
                if (adec_ctx_->ch_layout.nb_channels > 0) {
                    av_channel_layout_copy(&in_layout, &adec_ctx_->ch_layout);
                } else {
                    av_channel_layout_default(&in_layout, 2);
                }
                if (swr_alloc_set_opts2(&swr_ctx_, &out_layout, AV_SAMPLE_FMT_S16, 48000,
                                        &in_layout, adec_ctx_->sample_fmt, adec_ctx_->sample_rate,
                                        0, nullptr) < 0 ||
                    swr_init(swr_ctx_) < 0) {
                    swr_free(&swr_ctx_);
                }
                av_channel_layout_uninit(&out_layout);
                av_channel_layout_uninit(&in_layout);
            } else {
                avcodec_free_context(&adec_ctx_);
            }
        }
    }

    vframe_ = av_frame_alloc();
    aframe_ = av_frame_alloc();
    pkt_ = av_packet_alloc();
    if (!vframe_ || !aframe_ || !pkt_) {
        close();
        return false;
    }

    // Pre-decode frame 0 so the initial CopyToD3DTexture before Play() has valid pixels.
    first_frame_rgb565_.assign(static_cast<size_t>(width_) * height_ * 2u, 0);
    has_first_frame_ = decode_next_video_frame(first_frame_rgb565_.data(), width_ * 2u);
    std::printf("[VideoPlayer] opened %s (%ux%u @ %.2f fps, audio=%d)\n",
                path.c_str(), width_, height_, fps_, adec_ctx_ != nullptr ? 1 : 0);
    std::fflush(stdout);
    return true;
}

void VideoPlayer::start(bool virtual_clock) {
    if (!fmt_ctx_) return;
    playing_ = true;
    eof_ = false;
    virtual_elapsed_sec_ = 0.0;
    if (!virtual_clock) {
        start_time_ = std::chrono::steady_clock::now();
    }
}

void VideoPlayer::stop() {
    playing_ = false;
    if (mixer_) mixer_->clear_stream_pcm();
}

void VideoPlayer::decode_audio_packet(AVPacket* pkt) {
    if (!adec_ctx_ || !swr_ctx_ || !mixer_) return;
    if (avcodec_send_packet(adec_ctx_, pkt) < 0) return;
    while (avcodec_receive_frame(adec_ctx_, aframe_) == 0) {
        const int out_samples = swr_get_out_samples(swr_ctx_, aframe_->nb_samples);
        if (out_samples <= 0) continue;
        audio_scratch_.resize(static_cast<size_t>(out_samples) * 2u);
        uint8_t* out_planes[1] = {reinterpret_cast<uint8_t*>(audio_scratch_.data())};
        const int converted = swr_convert(swr_ctx_, out_planes, out_samples,
                                          const_cast<const uint8_t**>(aframe_->extended_data),
                                          aframe_->nb_samples);
        if (converted > 0) {
            mixer_->push_stream_pcm(audio_scratch_.data(), static_cast<uint32_t>(converted), 48000u);
        }
    }
}

bool VideoPlayer::decode_next_video_frame(uint8_t* dst_rgb565, uint32_t dst_pitch) {
    if (!fmt_ctx_ || !vdec_ctx_ || !sws_ctx_) return false;

    while (true) {
        int r = avcodec_receive_frame(vdec_ctx_, vframe_);
        if (r == 0) {
            uint8_t* dst_planes[1] = {dst_rgb565};
            int dst_linesizes[1] = {static_cast<int>(dst_pitch)};
            sws_scale(sws_ctx_, vframe_->data, vframe_->linesize, 0,
                      static_cast<int>(height_), dst_planes, dst_linesizes);
            if (vframe_->best_effort_timestamp != AV_NOPTS_VALUE) {
                const double raw_pts = static_cast<double>(vframe_->best_effort_timestamp) * v_time_base_;
                if (first_pts_sec_ < 0.0) first_pts_sec_ = raw_pts;
                current_pts_sec_ = std::max(0.0, raw_pts - first_pts_sec_);
            } else {
                current_pts_sec_ = static_cast<double>(decoded_frames_) / fps_;
            }
            ++decoded_frames_;
            return true;
        }
        if (r == AVERROR_EOF) {
            eof_ = true;
            playing_ = false;
            return false;
        }

        const int rr = av_read_frame(fmt_ctx_, pkt_);
        if (rr < 0) {
            avcodec_send_packet(vdec_ctx_, nullptr);
            continue;
        }
        if (pkt_->stream_index == video_stream_idx_) {
            avcodec_send_packet(vdec_ctx_, pkt_);
        } else if (pkt_->stream_index == audio_stream_idx_) {
            decode_audio_packet(pkt_);
        }
        av_packet_unref(pkt_);
    }
}

bool VideoPlayer::advance(uint8_t* dst_rgb565, uint32_t dst_pitch, bool virtual_clock) {
    if (!fmt_ctx_ || !dst_rgb565) return false;
    if (has_first_frame_) {
        const size_t row_bytes = static_cast<size_t>(width_) * 2u;
        for (uint32_t y = 0; y < height_; ++y) {
            std::memcpy(dst_rgb565 + static_cast<size_t>(y) * dst_pitch,
                        first_frame_rgb565_.data() + static_cast<size_t>(y) * row_bytes, row_bytes);
        }
        has_first_frame_ = false;
        if (!playing_) return true;
    }
    if (!playing_ || eof_) return false;

    double target_sec = 0.0;
    if (virtual_clock) {
        virtual_elapsed_sec_ += 1.0 / 60.0;
        target_sec = virtual_elapsed_sec_;
    } else {
        using namespace std::chrono;
        target_sec = duration<double>(steady_clock::now() - start_time_).count();
    }

    int guard = 0;
    while (current_pts_sec_ + (0.5 / fps_) < target_sec && guard < 8) {
        if (!decode_next_video_frame(dst_rgb565, dst_pitch)) {
            return false;
        }
        ++guard;
    }
    return !eof_;
}

} // namespace zweinx::runtime
