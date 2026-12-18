#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace zweinx::packs {

struct ItiImage {
    uint32_t width = 0;
    uint32_t height = 0;
    bool has_alpha = false;
    std::vector<uint8_t> rgb;
    std::vector<uint8_t> alpha_rgb;
};

struct Mmv3Frame {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgb24;
    std::vector<uint16_t> rgb565;
};

uint32_t exec_unpack(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out);
uint32_t exec_unpack_into(const uint8_t* src, size_t src_size, uint8_t* dst, size_t dst_cap);

bool bmp_load_iti(const std::string& path, ItiImage& out, bool load_raw_tail = false);

class Mmv3Decoder {
public:
    Mmv3Decoder() = default;
    ~Mmv3Decoder();

    Mmv3Decoder(const Mmv3Decoder&) = delete;
    Mmv3Decoder& operator=(const Mmv3Decoder&) = delete;

    bool open(const std::string& path);
    void close();
    bool decode_next_frame(Mmv3Frame& out);

private:
    std::FILE* fp_ = nullptr;
    uint32_t header_word0_ = 0;
    uint32_t header_word1_ = 0;
};

} // namespace zweinx::packs
