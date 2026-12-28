#include "astcenc.h"
#include "packs/packs.hpp"
#include "rhi/rhi.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

void downsample_box_2x2(const uint8_t* src, uint32_t sw, uint32_t sh,
                        uint8_t* dst, uint32_t dw, uint32_t dh, bool alpha_weighted) {
    for (uint32_t dy = 0; dy < dh; ++dy) {
        const uint32_t sy0 = std::min(sh - 1u, dy * 2u);
        const uint32_t sy1 = std::min(sh - 1u, dy * 2u + 1u);
        for (uint32_t dx = 0; dx < dw; ++dx) {
            const uint32_t sx0 = std::min(sw - 1u, dx * 2u);
            const uint32_t sx1 = std::min(sw - 1u, dx * 2u + 1u);
            const uint8_t* p00 = src + (static_cast<size_t>(sy0) * sw + sx0) * 4u;
            const uint8_t* p10 = src + (static_cast<size_t>(sy0) * sw + sx1) * 4u;
            const uint8_t* p01 = src + (static_cast<size_t>(sy1) * sw + sx0) * 4u;
            const uint8_t* p11 = src + (static_cast<size_t>(sy1) * sw + sx1) * 4u;
            uint8_t* out = dst + (static_cast<size_t>(dy) * dw + dx) * 4u;

            if (!alpha_weighted) {
                out[0] = static_cast<uint8_t>((p00[0] + p10[0] + p01[0] + p11[0] + 2u) >> 2u);
                out[1] = static_cast<uint8_t>((p00[1] + p10[1] + p01[1] + p11[1] + 2u) >> 2u);
                out[2] = static_cast<uint8_t>((p00[2] + p10[2] + p01[2] + p11[2] + 2u) >> 2u);
                out[3] = static_cast<uint8_t>((p00[3] + p10[3] + p01[3] + p11[3] + 2u) >> 2u);
            } else {
                const uint32_t a0 = p00[3], a1 = p10[3], a2 = p01[3], a3 = p11[3];
                const uint32_t asum = a0 + a1 + a2 + a3;
                out[3] = static_cast<uint8_t>((asum + 2u) >> 2u);
                if (asum > 0u) {
                    out[0] = static_cast<uint8_t>((p00[0] * a0 + p10[0] * a1 + p01[0] * a2 + p11[0] * a3 + asum / 2u) / asum);
                    out[1] = static_cast<uint8_t>((p00[1] * a0 + p10[1] * a1 + p01[1] * a2 + p11[1] * a3 + asum / 2u) / asum);
                    out[2] = static_cast<uint8_t>((p00[2] * a0 + p10[2] * a1 + p01[2] * a2 + p11[2] * a3 + asum / 2u) / asum);
                } else {
                    out[0] = static_cast<uint8_t>((p00[0] + p10[0] + p01[0] + p11[0] + 2u) >> 2u);
                    out[1] = static_cast<uint8_t>((p00[1] + p10[1] + p01[1] + p11[1] + 2u) >> 2u);
                    out[2] = static_cast<uint8_t>((p00[2] + p10[2] + p01[2] + p11[2] + 2u) >> 2u);
                }
            }
        }
    }
}

bool is_cached_zast_up_to_date(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    if (!fs::exists(dst, ec)) return false;
    const auto src_t = fs::last_write_time(src, ec);
    if (ec) return false;
    const auto dst_t = fs::last_write_time(dst, ec);
    if (ec || dst_t < src_t) return false;
    std::FILE* fp = std::fopen(dst.c_str(), "rb");
    if (!fp) return false;
    uint8_t hdr[24]{};
    const size_t n = std::fread(hdr, 1, sizeof(hdr), fp);
    std::fclose(fp);
    if (n < 16u) return false;
    const uint32_t zm = static_cast<uint32_t>(hdr[12]) | (static_cast<uint32_t>(hdr[13]) << 8) |
                        (static_cast<uint32_t>(hdr[14]) << 16) | (static_cast<uint32_t>(hdr[15]) << 24);
    return zm == zweinx::packs::ZastTexture::kMagic;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: %s <input_dir> <output_dir> [--quality fast|medium|thorough] [--threads N]\n", argv[0]);
        return 1;
    }
    const fs::path in_root = argv[1];
    const fs::path out_root = argv[2];
    float quality = ASTCENC_PRE_MEDIUM;
    unsigned int num_threads = std::max(1u, std::thread::hardware_concurrency());

    for (int i = 3; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--quality" && i + 1 < argc) {
            const std::string q = argv[++i];
            if (q == "fast") quality = ASTCENC_PRE_FAST;
            else if (q == "medium") quality = ASTCENC_PRE_MEDIUM;
            else if (q == "thorough") quality = ASTCENC_PRE_THOROUGH;
        } else if (arg == "--threads" && i + 1 < argc) {
            num_threads = std::max(1u, static_cast<unsigned int>(std::atoi(argv[++i])));
        }
    }

    std::vector<fs::path> iti_files;
    for (const auto& entry : fs::recursive_directory_iterator(in_root)) {
        if (!entry.is_regular_file()) continue;
        std::string ext = entry.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".iti") {
            iti_files.push_back(entry.path());
        }
    }
    std::sort(iti_files.begin(), iti_files.end());

    const auto t0 = std::chrono::steady_clock::now();
    std::atomic<size_t> next_idx{0};
    std::atomic<uint64_t> converted{0}, cached{0}, copied{0}, failed{0};
    std::atomic<uint64_t> in_bytes{0}, out_bytes{0};

    auto worker = [&]() {
        astcenc_config cfg{};
        if (astcenc_config_init(ASTCENC_PRF_LDR, 4, 4, 1, quality, 0, &cfg) != ASTCENC_SUCCESS) {
            return;
        }
        astcenc_context* ctx = nullptr;
        if (astcenc_context_alloc(&cfg, 1, &ctx, nullptr) != ASTCENC_SUCCESS || !ctx) {
            return;
        }

        const astcenc_swizzle swz{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
        std::vector<uint8_t> cur_rgba;
        std::vector<uint8_t> next_rgba;

        while (true) {
            const size_t idx = next_idx.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= iti_files.size()) break;

            const fs::path& src = iti_files[idx];
            const fs::path rel = fs::relative(src, in_root);
            const fs::path dst = out_root / rel;
            std::error_code ec;
            fs::create_directories(dst.parent_path(), ec);

            const uint64_t src_sz = fs::file_size(src, ec);
            in_bytes.fetch_add(src_sz, std::memory_order_relaxed);

            if (is_cached_zast_up_to_date(src, dst)) {
                out_bytes.fetch_add(fs::file_size(dst, ec), std::memory_order_relaxed);
                cached.fetch_add(1u, std::memory_order_relaxed);
                continue;
            }

            zweinx::packs::ItiImage img;
            const bool decoded = zweinx::packs::bmp_load_iti(src.string(), img, false) ||
                                 zweinx::packs::bmp_load_iti(src.string(), img, true);
            const size_t px_count = static_cast<size_t>(img.width) * img.height;
            if (!decoded || img.width == 0u || img.height == 0u || img.rgb.size() < px_count * 3u ||
                (img.has_alpha && img.alpha_rgb.size() < px_count * 3u)) {
                fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
                out_bytes.fetch_add(src_sz, std::memory_order_relaxed);
                copied.fetch_add(1u, std::memory_order_relaxed);
                continue;
            }

            // Packs.dll ITI JPEG/raw channels are BGR24; alpha channel lives in alpha_rgb[i*3 + 0].
            cur_rgba.resize(px_count * 4u);
            bool all_opaque = true;
            if (img.has_alpha) {
                for (size_t i = 0; i < px_count; ++i) {
                    const uint8_t a = img.alpha_rgb[i * 3u + 0u];
                    cur_rgba[i * 4u + 0u] = img.rgb[i * 3u + 2u];
                    cur_rgba[i * 4u + 1u] = img.rgb[i * 3u + 1u];
                    cur_rgba[i * 4u + 2u] = img.rgb[i * 3u + 0u];
                    cur_rgba[i * 4u + 3u] = a;
                    if (a != 255u) all_opaque = false;
                }
            } else {
                for (size_t i = 0; i < px_count; ++i) {
                    cur_rgba[i * 4u + 0u] = img.rgb[i * 3u + 2u];
                    cur_rgba[i * 4u + 1u] = img.rgb[i * 3u + 1u];
                    cur_rgba[i * 4u + 2u] = img.rgb[i * 3u + 0u];
                    cur_rgba[i * 4u + 3u] = 255u;
                }
            }

            const uint32_t mip_levels = zweinx::rhi::calc_full_mip_levels(img.width, img.height);
            const size_t total_bytes = zweinx::rhi::calc_astc4x4_mip_bytes(img.width, img.height, mip_levels);

            zweinx::packs::ZastTexture zast{};
            zast.width = img.width;
            zast.height = img.height;
            zast.mip_levels = static_cast<uint8_t>(mip_levels);
            zast.has_alpha = img.has_alpha;
            zast.all_pixels_opaque = all_opaque;
            zast.mip_data.resize(total_bytes);

            size_t out_off = 0;
            uint32_t lw = img.width, lh = img.height;
            bool ok = true;
            for (uint32_t lvl = 0; lvl < mip_levels; ++lvl) {
                const size_t lvl_bytes = zweinx::rhi::calc_astc4x4_level_bytes(lw, lh);
                void* slice_ptr = cur_rgba.data();
                astcenc_image aimg{};
                aimg.dim_x = lw;
                aimg.dim_y = lh;
                aimg.dim_z = 1;
                aimg.data_type = ASTCENC_TYPE_U8;
                aimg.data = &slice_ptr;

                astcenc_compress_reset(ctx);
                if (astcenc_compress_image(ctx, &aimg, &swz, zast.mip_data.data() + out_off, lvl_bytes, 0) != ASTCENC_SUCCESS) {
                    ok = false;
                    break;
                }
                out_off += lvl_bytes;

                if (lvl + 1u < mip_levels) {
                    const uint32_t nw = std::max(1u, lw >> 1u);
                    const uint32_t nh = std::max(1u, lh >> 1u);
                    next_rgba.resize(static_cast<size_t>(nw) * nh * 4u);
                    downsample_box_2x2(cur_rgba.data(), lw, lh, next_rgba.data(), nw, nh, !all_opaque);
                    cur_rgba.swap(next_rgba);
                    lw = nw;
                    lh = nh;
                }
            }

            if (ok && zweinx::packs::write_iti_zast(dst.string(), zast)) {
                out_bytes.fetch_add(fs::file_size(dst, ec), std::memory_order_relaxed);
                converted.fetch_add(1u, std::memory_order_relaxed);
            } else {
                fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
                out_bytes.fetch_add(src_sz, std::memory_order_relaxed);
                failed.fetch_add(1u, std::memory_order_relaxed);
            }
        }

        astcenc_context_free(ctx);
    };

    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (unsigned int t = 0; t < num_threads; ++t) {
        threads.emplace_back(worker);
    }
    for (auto& th : threads) {
        th.join();
    }

    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("[iti2astc] files=%zu converted=%llu cached=%llu copied=%llu failed=%llu | %.1f MB -> %.1f MB | %.2fs (%u threads)\n",
                iti_files.size(),
                static_cast<unsigned long long>(converted.load()),
                static_cast<unsigned long long>(cached.load()),
                static_cast<unsigned long long>(copied.load()),
                static_cast<unsigned long long>(failed.load()),
                static_cast<double>(in_bytes.load()) / (1024.0 * 1024.0),
                static_cast<double>(out_bytes.load()) / (1024.0 * 1024.0),
                secs, num_threads);
    return failed.load() == 0u ? 0 : 1;
}
