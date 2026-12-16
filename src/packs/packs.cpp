#include "packs/packs.hpp"

#include <algorithm>
#include <csetjmp>
#include <cstring>
#include <jpeglib.h>

namespace zweinx::packs {
namespace {

uint16_t read_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

struct BitReader {
    const uint8_t* base = nullptr;
    size_t pos = 0;
    size_t limit = 0;
    uint16_t bit_buf = 0;
    int bits_left = 0;

    bool init_block() {
        if (pos + 2 > limit) {
            return false;
        }
        // Matches Packs.dll FUN_100063c0: byte 0 is skipped, byte 1 seeds 8-bit shift buffer.
        bit_buf = base[pos + 1];
        bits_left = 8;
        pos += 2;
        return true;
    }

    bool read_bit(uint32_t& bit_out) {
        if (bits_left == 0) {
            if (pos + 2 > limit) {
                return false;
            }
            bit_buf = read_u16_le(base + pos);
            bits_left = 16;
            pos += 2;
        }
        bit_out = bit_buf & 1u;
        bit_buf >>= 1;
        --bits_left;
        return true;
    }

    bool read_bits_msb(int count, uint32_t& val_out) {
        uint32_t v = 0;
        for (int i = 0; i < count; ++i) {
            uint32_t b = 0;
            if (!read_bit(b)) {
                return false;
            }
            v = (v << 1) | b;
        }
        val_out = v;
        return true;
    }

    bool read_byte(uint8_t& byte_out) {
        if (pos >= limit) {
            return false;
        }
        byte_out = base[pos++];
        return true;
    }
};

struct JpegErrorMgr {
    jpeg_error_mgr pub;
    jmp_buf env;
};

void jpeg_error_exit(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<JpegErrorMgr*>(cinfo->err);
    longjmp(err->env, 1);
}

bool decode_jpeg_from_mem(const uint8_t* data, size_t size, std::vector<uint8_t>& rgb_out, uint32_t& w_out, uint32_t& h_out) {
    jpeg_decompress_struct cinfo{};
    JpegErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_error_exit;

    if (setjmp(jerr.env)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, static_cast<unsigned long>(size));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);

    w_out = cinfo.output_width;
    h_out = cinfo.output_height;
    const size_t stride = static_cast<size_t>(w_out) * 3;
    rgb_out.resize(stride * h_out);

    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = rgb_out.data() + static_cast<size_t>(cinfo.output_scanline) * stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

} // namespace

uint32_t exec_unpack(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out) {
    if (!src || src_size < 10) {
        return 0;
    }
    constexpr uint32_t kMaxUnpacked = 0x3ee100;
    const uint32_t expected_size = read_u32_le(src);
    if (expected_size == 0 || expected_size > kMaxUnpacked) {
        return 0;
    }

    out.clear();
    out.reserve(expected_size);

    size_t pos = 8;
    size_t consumed = 0;

    while (consumed < src_size - 8 && pos + 2 <= src_size) {
        const uint16_t block_size = read_u16_le(src + pos);
        if (consumed + block_size >= src_size) {
            break;
        }
        pos += 2;

        BitReader br{src, pos, src_size, 0, 0};
        if (!br.init_block()) {
            return 0;
        }

        const size_t block_out_start = out.size();
        bool block_done = false;
        while (!block_done) {
            uint32_t b0 = 0;
            if (!br.read_bit(b0)) {
                return 0;
            }
            if (b0 == 0) {
                uint8_t lit = 0;
                if (!br.read_byte(lit) || out.size() >= expected_size) {
                    return 0;
                }
                out.push_back(lit);
                continue;
            }

            uint32_t b1 = 0;
            if (!br.read_bit(b1)) {
                return 0;
            }

            uint32_t dist = 0;
            if (b1 == 0) {
                uint8_t d8 = 0;
                if (!br.read_byte(d8)) {
                    return 0;
                }
                dist = d8;
            } else {
                uint32_t hi = 0;
                uint8_t lo = 0;
                if (!br.read_bits_msb(5, hi) || !br.read_byte(lo)) {
                    return 0;
                }
                dist = (hi << 8) | lo;
                if (dist == 0) {
                    block_done = true;
                    continue;
                }
                if (dist == 1) {
                    uint32_t long_rle = 0;
                    uint32_t run_base = 0;
                    if (!br.read_bit(long_rle) || !br.read_bits_msb(4, run_base)) {
                        return 0;
                    }
                    if (long_rle != 0) {
                        uint8_t extra = 0;
                        if (!br.read_byte(extra)) {
                            return 0;
                        }
                        run_base = (run_base << 8) | extra;
                    }
                    uint8_t fill = 0;
                    if (!br.read_byte(fill)) {
                        return 0;
                    }
                    const uint32_t count = run_base + 0x0e;
                    if (out.size() + count > expected_size) {
                        return 0;
                    }
                    out.insert(out.end(), count, fill);
                    continue;
                }
            }

            uint32_t len = 0;
            uint32_t lb = 0;
            if (!br.read_bit(lb)) {
                return 0;
            }
            if (lb != 0) {
                len = 2;
            } else if (!br.read_bit(lb)) {
                return 0;
            } else if (lb != 0) {
                len = 3;
            } else if (!br.read_bit(lb)) {
                return 0;
            } else if (lb != 0) {
                len = 4;
            } else if (!br.read_bit(lb)) {
                return 0;
            } else if (lb != 0) {
                len = 5;
            } else if (!br.read_bit(lb)) {
                return 0;
            } else if (lb != 0) {
                uint32_t extra3 = 0;
                if (!br.read_bits_msb(3, extra3)) {
                    return 0;
                }
                len = extra3 + 6;
            } else {
                uint8_t extra8 = 0;
                if (!br.read_byte(extra8)) {
                    return 0;
                }
                len = static_cast<uint32_t>(extra8) + 0x0e;
            }

            if (dist == 0 || dist > out.size() - block_out_start || out.size() + len > expected_size) {
                return 0;
            }
            for (uint32_t i = 0; i < len; ++i) {
                const uint8_t v = out[out.size() - dist];
                out.push_back(v);
            }
        }

        pos = br.pos;
        if (pos >= src_size) {
            break;
        }
        const uint8_t has_more = src[pos++];
        consumed += static_cast<size_t>(block_size) + 1;
        if (has_more == 0) {
            break;
        }
    }

    return static_cast<uint32_t>(out.size());
}

bool bmp_load_iti(const std::string& path, ItiImage& out, bool load_raw_tail) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        return false;
    }

    uint8_t hdr[12]{};
    if (std::fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        std::fclose(fp);
        return false;
    }

    const uint32_t magic = read_u32_le(hdr);
    if (magic != 0x378 && magic != 0x379) {
        std::fclose(fp);
        return false;
    }

    out.has_alpha = (magic == 0x379);
    out.width = read_u32_le(hdr + 4);
    out.height = read_u32_le(hdr + 8);
    out.rgb.clear();
    out.alpha_rgb.clear();

    uint8_t sz_buf[4]{};
    if (std::fread(sz_buf, 1, 4, fp) != 4) {
        std::fclose(fp);
        return false;
    }
    const uint32_t rgb_jpeg_sz = read_u32_le(sz_buf);

    if (!load_raw_tail) {
        std::vector<uint8_t> jpg(rgb_jpeg_sz);
        if (std::fread(jpg.data(), 1, rgb_jpeg_sz, fp) != rgb_jpeg_sz) {
            std::fclose(fp);
            return false;
        }
        uint32_t dw = 0, dh = 0;
        if (!decode_jpeg_from_mem(jpg.data(), jpg.size(), out.rgb, dw, dh)) {
            std::fclose(fp);
            return false;
        }
        if (out.has_alpha) {
            if (std::fread(sz_buf, 1, 4, fp) != 4) {
                std::fclose(fp);
                return false;
            }
            const uint32_t alpha_jpeg_sz = read_u32_le(sz_buf);
            std::vector<uint8_t> ajpg(alpha_jpeg_sz);
            if (std::fread(ajpg.data(), 1, alpha_jpeg_sz, fp) != alpha_jpeg_sz) {
                std::fclose(fp);
                return false;
            }
            uint32_t aw = 0, ah = 0;
            if (!decode_jpeg_from_mem(ajpg.data(), ajpg.size(), out.alpha_rgb, aw, ah)) {
                std::fclose(fp);
                return false;
            }
        }
    } else {
        std::fseek(fp, static_cast<long>(rgb_jpeg_sz), SEEK_CUR);
        if (out.has_alpha) {
            if (std::fread(sz_buf, 1, 4, fp) != 4) {
                std::fclose(fp);
                return false;
            }
            const uint32_t alpha_jpeg_sz = read_u32_le(sz_buf);
            std::fseek(fp, static_cast<long>(alpha_jpeg_sz), SEEK_CUR);
        }
        const size_t raw_bytes = static_cast<size_t>(out.width) * out.height * 3;
        out.rgb.resize(raw_bytes);
        if (std::fread(out.rgb.data(), 1, raw_bytes, fp) != raw_bytes) {
            std::fclose(fp);
            return false;
        }
        if (out.has_alpha) {
            out.alpha_rgb.resize(raw_bytes);
            if (std::fread(out.alpha_rgb.data(), 1, raw_bytes, fp) != raw_bytes) {
                std::fclose(fp);
                return false;
            }
        }
    }

    std::fclose(fp);
    return true;
}

Mmv3Decoder::~Mmv3Decoder() {
    close();
}

bool Mmv3Decoder::open(const std::string& path) {
    close();
    fp_ = std::fopen(path.c_str(), "rb");
    if (!fp_) {
        return false;
    }
    uint8_t hdr[8]{};
    if (std::fread(hdr, 1, sizeof(hdr), fp_) != sizeof(hdr)) {
        close();
        return false;
    }
    header_word0_ = read_u32_le(hdr);
    header_word1_ = read_u32_le(hdr + 4);
    return true;
}

void Mmv3Decoder::close() {
    if (fp_) {
        std::fclose(fp_);
        fp_ = nullptr;
    }
}

bool Mmv3Decoder::seek_frame_table() {
    if (!fp_) {
        return false;
    }
    uint8_t buf[4]{};
    if (std::fread(buf, 1, 4, fp_) != 4) {
        return false;
    }
    const uint32_t target = read_u32_le(buf);
    if (target == 0) {
        return false;
    }
    return std::fseek(fp_, static_cast<long>(target), SEEK_SET) == 0;
}

bool Mmv3Decoder::decode_next_frame(Mmv3Frame& out) {
    if (!fp_) {
        return false;
    }
    uint8_t buf[4]{};
    if (std::fread(buf, 1, 4, fp_) != 4) {
        return false;
    }
    const uint32_t next_offset = read_u32_le(buf);
    if (next_offset == 0) {
        return false;
    }

    const long frame_start = std::ftell(fp_);
    if (frame_start < 0 || static_cast<uint32_t>(frame_start) >= next_offset) {
        return false;
    }
    const size_t frame_bytes = static_cast<size_t>(next_offset) - static_cast<size_t>(frame_start);
    std::vector<uint8_t> jpg(frame_bytes);
    if (std::fread(jpg.data(), 1, frame_bytes, fp_) != frame_bytes) {
        return false;
    }

    if (!decode_jpeg_from_mem(jpg.data(), jpg.size(), out.rgb24, out.width, out.height)) {
        return false;
    }

    const size_t px_count = static_cast<size_t>(out.width) * out.height;
    out.rgb565.resize(px_count);
    for (size_t i = 0; i < px_count; ++i) {
        const uint8_t r = out.rgb24[i * 3 + 0];
        const uint8_t g = out.rgb24[i * 3 + 1];
        const uint8_t b = out.rgb24[i * 3 + 2];
        out.rgb565[i] = static_cast<uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
    }

    std::fseek(fp_, static_cast<long>(next_offset), SEEK_SET);
    return true;
}

} // namespace zweinx::packs
