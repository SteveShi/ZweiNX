#include "packs/packs.hpp"
#include "rhi/rhi.hpp"

#include <algorithm>
#include <csetjmp>
#include <cstdio>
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

uint32_t exec_unpack_into(const uint8_t* src, size_t src_size, uint8_t* dst, size_t dst_cap) {
    if (!src || !dst || src_size < 10) {
        return 0;
    }
    constexpr uint32_t kMaxUnpacked = 0x3ee100;
    const uint32_t expected_size = read_u32_le(src);
    if (expected_size == 0 || expected_size > kMaxUnpacked || dst_cap < expected_size) {
        return 0;
    }
    // Original Packs.dll ExecPack computes block count as (size + 0xffef) / 0x7ff0,
    // which emits a trailing 1-byte dummy block after all expected_size bytes.
    const size_t max_decoded = static_cast<size_t>(expected_size) + 64u;
    size_t out_pos = 0;

    size_t pos = 8;
    size_t consumed = 0;

    auto write_byte = [&](uint8_t v) {
        if (out_pos < dst_cap) dst[out_pos] = v;
        ++out_pos;
    };

    while (consumed < src_size && pos + 2 <= src_size) {
        const uint16_t block_size = read_u16_le(src + pos);
        if (consumed + block_size >= src_size) {
            break;
        }
        pos += 2;

        BitReader br{src, pos, src_size, 0, 0};
        if (!br.init_block()) {
            return 0;
        }

        const size_t block_out_start = out_pos;
        bool block_done = false;
        while (!block_done) {
            uint32_t b0 = 0;
            if (!br.read_bit(b0)) {
                return 0;
            }
            if (b0 == 0) {
                uint8_t lit = 0;
                if (!br.read_byte(lit) || out_pos >= max_decoded) {
                    return 0;
                }
                write_byte(lit);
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
                    if (out_pos + count > max_decoded) {
                        return 0;
                    }
                    if (out_pos < dst_cap) {
                        const size_t n = std::min<size_t>(count, dst_cap - out_pos);
                        std::memset(dst + out_pos, fill, n);
                    }
                    out_pos += count;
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

            if (dist == 0 || dist > out_pos - block_out_start || out_pos + len > max_decoded) {
                return 0;
            }
            if (out_pos + len <= dst_cap) {
                if (dist >= len) {
                    std::memcpy(dst + out_pos, dst + out_pos - dist, len);
                } else if (dist == 1u) {
                    std::memset(dst + out_pos, dst[out_pos - 1u], len);
                } else {
                    for (uint32_t i = 0; i < len; ++i) {
                        dst[out_pos + i] = dst[out_pos + i - dist];
                    }
                }
                out_pos += len;
            } else {
                for (uint32_t i = 0; i < len; ++i) {
                    const size_t sidx = out_pos - dist;
                    const uint8_t v = (sidx < dst_cap) ? dst[sidx] : 0u;
                    write_byte(v);
                }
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

    return static_cast<uint32_t>(std::min<size_t>(out_pos, expected_size));
}

uint32_t exec_unpack(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out) {
    if (!src || src_size < 10) {
        return 0;
    }
    constexpr uint32_t kMaxUnpacked = 0x3ee100;
    const uint32_t expected_size = read_u32_le(src);
    if (expected_size == 0 || expected_size > kMaxUnpacked) {
        return 0;
    }
    out.resize(expected_size);
    const uint32_t decoded = exec_unpack_into(src, src_size, out.data(), out.size());
    out.resize(decoded);
    return decoded;
}

namespace {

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

} // namespace

bool bmp_load_iti(const std::string& path, ItiImage& out, bool load_raw_tail) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        return false;
    }

    if (file_seek64(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return false;
    }
    const int64_t file_size_off = file_tell64(fp);
    if (file_size_off < 16 || file_seek64(fp, 0, SEEK_SET) != 0) {
        std::fclose(fp);
        return false;
    }
    const uint64_t file_size = static_cast<uint64_t>(file_size_off);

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
    if (out.width == 0 || out.height == 0 || out.width > 8192u || out.height > 8192u ||
        static_cast<uint64_t>(out.width) * out.height > 64ull * 1024ull * 1024ull) {
        std::fclose(fp);
        return false;
    }
    out.rgb.clear();
    out.alpha_rgb.clear();

    uint8_t sz_buf[4]{};
    if (std::fread(sz_buf, 1, 4, fp) != 4) {
        std::fclose(fp);
        return false;
    }
    const uint32_t rgb_jpeg_sz = read_u32_le(sz_buf);
    if (rgb_jpeg_sz == 0 || 16ull + rgb_jpeg_sz > file_size) {
        std::fclose(fp);
        return false;
    }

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
            const int64_t cur_pos = file_tell64(fp);
            if (alpha_jpeg_sz == 0 || cur_pos < 0 || static_cast<uint64_t>(cur_pos) + alpha_jpeg_sz > file_size) {
                std::fclose(fp);
                return false;
            }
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
        if (file_seek64(fp, static_cast<int64_t>(rgb_jpeg_sz), SEEK_CUR) != 0) {
            std::fclose(fp);
            return false;
        }
        if (out.has_alpha) {
            if (std::fread(sz_buf, 1, 4, fp) != 4) {
                std::fclose(fp);
                return false;
            }
            const uint32_t alpha_jpeg_sz = read_u32_le(sz_buf);
            const int64_t cur_pos = file_tell64(fp);
            if (cur_pos < 0 || static_cast<uint64_t>(cur_pos) + alpha_jpeg_sz > file_size ||
                file_seek64(fp, static_cast<int64_t>(alpha_jpeg_sz), SEEK_CUR) != 0) {
                std::fclose(fp);
                return false;
            }
        }
        const uint64_t raw_bytes_u64 = static_cast<uint64_t>(out.width) * out.height * 3ull;
        const uint64_t need_bytes = out.has_alpha ? raw_bytes_u64 * 2ull : raw_bytes_u64;
        const int64_t cur_pos = file_tell64(fp);
        if (cur_pos < 0 || static_cast<uint64_t>(cur_pos) + need_bytes > file_size) {
            std::fclose(fp);
            return false;
        }
        const size_t raw_bytes = static_cast<size_t>(raw_bytes_u64);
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

bool bmp_load_iti_zast(const std::string& path, ZastTexture& out) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    uint8_t hdr[24]{};
    if (std::fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        std::fclose(fp);
        return false;
    }
    const uint32_t iti_magic = read_u32_le(hdr + 0);
    const uint32_t width = read_u32_le(hdr + 4);
    const uint32_t height = read_u32_le(hdr + 8);
    const uint32_t zast_magic = read_u32_le(hdr + 12);
    const uint16_t version = static_cast<uint16_t>(hdr[16] | (static_cast<uint16_t>(hdr[17]) << 8));
    const uint8_t mip_levels = hdr[18];
    const uint8_t flags = hdr[19];
    const uint32_t payload_bytes = read_u32_le(hdr + 20);

    if ((iti_magic != 0x378u && iti_magic != 0x379u) ||
        zast_magic != ZastTexture::kMagic ||
        version != ZastTexture::kVersion ||
        width == 0u || height == 0u || width > 8192u || height > 8192u ||
        mip_levels == 0u || mip_levels > 16u) {
        std::fclose(fp);
        return false;
    }

    const size_t expected = rhi::calc_astc4x4_mip_bytes(width, height, mip_levels);
    if (expected == 0u || payload_bytes != expected) {
        std::fclose(fp);
        return false;
    }

    out.width = width;
    out.height = height;
    out.mip_levels = mip_levels;
    out.has_alpha = (iti_magic == 0x379u) || ((flags & ZastTexture::kFlagHasAlpha) != 0u);
    out.all_pixels_opaque = !out.has_alpha || ((flags & ZastTexture::kFlagAllPixelsOpaque) != 0u);
    out.mip_data.resize(payload_bytes);
    const bool ok = (std::fread(out.mip_data.data(), 1, payload_bytes, fp) == payload_bytes);
    std::fclose(fp);
    if (!ok) {
        out.mip_data.clear();
        return false;
    }
    return true;
}

bool write_iti_zast(const std::string& path, const ZastTexture& tex) {
    if (tex.width == 0u || tex.height == 0u || tex.mip_levels == 0u || tex.mip_levels > 16u) {
        return false;
    }
    const size_t expected = rhi::calc_astc4x4_mip_bytes(tex.width, tex.height, tex.mip_levels);
    if (expected == 0u || tex.mip_data.size() != expected || expected > UINT32_MAX) {
        return false;
    }
    std::FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;

    auto write_u32_le = [](uint8_t* p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v & 0xffu);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
        p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
        p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
    };

    uint8_t hdr[24]{};
    write_u32_le(hdr + 0, tex.has_alpha ? 0x379u : 0x378u);
    write_u32_le(hdr + 4, tex.width);
    write_u32_le(hdr + 8, tex.height);
    write_u32_le(hdr + 12, ZastTexture::kMagic);
    hdr[16] = static_cast<uint8_t>(ZastTexture::kVersion & 0xffu);
    hdr[17] = static_cast<uint8_t>((ZastTexture::kVersion >> 8) & 0xffu);
    hdr[18] = tex.mip_levels;
    hdr[19] = static_cast<uint8_t>((tex.all_pixels_opaque ? ZastTexture::kFlagAllPixelsOpaque : 0u) |
                                   (tex.has_alpha ? ZastTexture::kFlagHasAlpha : 0u));
    write_u32_le(hdr + 20, static_cast<uint32_t>(expected));

    const bool ok = (std::fwrite(hdr, 1, sizeof(hdr), fp) == sizeof(hdr)) &&
                    (std::fwrite(tex.mip_data.data(), 1, tex.mip_data.size(), fp) == tex.mip_data.size());
    std::fclose(fp);
    return ok;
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
