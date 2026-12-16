#include "packs/packs.hpp"
#include "runtime/guest_arena.hpp"
#include "runtime/vfs.hpp"

#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

void test_exec_unpack_synthetic_bitexact() {
    // Construct a valid single-block ExecUnpack stream:
    // Output: "ABCDABCD" (8 bytes) + 16x 'Z' (RLE run count=2 -> 2+14=16) = 24 bytes.
    // Bit stream layout (FUN_100063c0):
    //   skip byte0=0, initial 8-bit seed byte1 (LSB-first), then 16-bit LE refills.
    //   0 -> literal 'A'
    //   0 -> literal 'B'
    //   0 -> literal 'C'
    //   0 -> literal 'D'
    //   1, 0 -> 8-bit dist=4, len=4 (0, 0, 1)  => "ABCD"
    //   1, 1 -> 5-bit hi=00000, lo=1 (dist=1 => RLE), long=0, 4-bit run=0010 (2 => 16x), fill='Z'
    //   1, 1 -> 5-bit hi=00000, lo=0 (dist=0 => end of block)
    struct BitWriter {
        std::vector<uint8_t> bytes;
        size_t ctrl_pos = 0;
        uint16_t cur = 0;
        int count = 0;
        bool first_byte = true;

        void start_block() {
            bytes.push_back(0x00); // skipped byte 0
            ctrl_pos = bytes.size();
            bytes.push_back(0x00); // 8-bit initial seed
            cur = 0;
            count = 0;
            first_byte = true;
        }

        void flush_ctrl() {
            if (first_byte) {
                bytes[ctrl_pos] = static_cast<uint8_t>(cur & 0xffu);
            } else {
                bytes[ctrl_pos] = static_cast<uint8_t>(cur & 0xffu);
                bytes[ctrl_pos + 1] = static_cast<uint8_t>((cur >> 8) & 0xffu);
            }
        }

        void write_bit(uint32_t b) {
            const int cap = first_byte ? 8 : 16;
            if (count == cap) {
                flush_ctrl();
                ctrl_pos = bytes.size();
                bytes.push_back(0x00);
                bytes.push_back(0x00);
                cur = 0;
                count = 0;
                first_byte = false;
            }
            cur |= static_cast<uint16_t>((b & 1u) << count);
            ++count;
        }

        void write_bits_msb(int n, uint32_t v) {
            for (int i = n - 1; i >= 0; --i) {
                write_bit((v >> i) & 1u);
            }
        }

        void write_byte(uint8_t b) {
            bytes.push_back(b);
        }

        void finish() {
            flush_ctrl();
        }
    };

    BitWriter bw;
    bw.start_block();
    for (char c : std::string("ABCD")) {
        bw.write_bit(0);
        bw.write_byte(static_cast<uint8_t>(c));
    }
    // LZSS match dist=4, len=4 (bits: 1, 0, byte 4, len bits 0,0,1)
    bw.write_bit(1);
    bw.write_bit(0);
    bw.write_byte(4);
    bw.write_bit(0);
    bw.write_bit(0);
    bw.write_bit(1);
    // RLE run: dist=1 (1, 1, 5b=0, byte=1), long=0, 4b=2 (count=16), fill='Z'
    bw.write_bit(1);
    bw.write_bit(1);
    bw.write_bits_msb(5, 0);
    bw.write_byte(1);
    bw.write_bit(0);
    bw.write_bits_msb(4, 2);
    bw.write_byte('Z');
    // End of block: dist=0 (1, 1, 5b=0, byte=0)
    bw.write_bit(1);
    bw.write_bit(1);
    bw.write_bits_msb(5, 0);
    bw.write_byte(0);
    bw.finish();

    std::vector<uint8_t> packet;
    const uint32_t expected_sz = 24;
    const uint32_t num_blocks = 1;
    const uint16_t blk_sz = static_cast<uint16_t>(bw.bytes.size() + 2);
    auto push32 = [&](uint32_t v) {
        for (int i = 0; i < 4; ++i) packet.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xffu));
    };
    push32(expected_sz);
    push32(num_blocks);
    packet.push_back(static_cast<uint8_t>(blk_sz & 0xffu));
    packet.push_back(static_cast<uint8_t>((blk_sz >> 8) & 0xffu));
    packet.insert(packet.end(), bw.bytes.begin(), bw.bytes.end());
    packet.push_back(0x00); // has_more = 0

    std::vector<uint8_t> unpacked;
    const uint32_t out_sz = zweinx::packs::exec_unpack(packet.data(), packet.size(), unpacked);
    assert(out_sz == expected_sz);
    const std::string expected = "ABCDABCD" + std::string(16, 'Z');
    assert(std::string(unpacked.begin(), unpacked.end()) == expected);
    std::cout << "[PASS] Packs::exec_unpack LZSS+RLE verified (" << out_sz << " bytes)\n";
}

} // namespace

int main(int argc, char** argv) {
    test_exec_unpack_synthetic_bitexact();

    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <path-to-Zwei-The-Ilvard-Insurrection>\n";
        return 1;
    }
    const std::string game_dir = argv[1];

    // 1. VFS case-insensitive mount & Zwei2.def
    zweinx::runtime::Vfs vfs;
    assert(vfs.mount_directory(game_dir));
    assert(vfs.indexed_file_count() > 9000);
    std::cout << "[PASS] Vfs indexed " << vfs.indexed_file_count() << " real game files\n";

    assert(vfs.resolve("SYS\\ddfont8s.dat").has_value());
    assert(vfs.resolve("sys\\TitleW_hd.itm").has_value());
    assert(vfs.resolve("SYS_J\\text01.itm").has_value());
    assert(vfs.resolve("chr\\obx0300.iti").has_value());
    assert(vfs.resolve("eff\\ef_4032.iti").has_value());
    assert(vfs.resolve("SYS\\cation01.mmv").has_value());

    zweinx::runtime::Zwei2Config cfg;
    assert(vfs.load_zwei2_def(cfg));
    assert(cfg.game_fps == 60);
    assert(cfg.hd_assets == 1);
    assert(cfg.hd_fonts == 1);
    std::cout << "[PASS] Zwei2.def parsed: " << cfg.resolution_w << "x" << cfg.resolution_h
              << " GAMEFPS=" << cfg.game_fps << " HDASSETS=" << cfg.hd_assets << "\n";

    // 2. GuestArena PE32 load of real ZWEI2PDX9.exe
    zweinx::runtime::GuestArena arena;
    std::string err;
    const auto exe_path = vfs.resolve("ZWEI2PDX9.exe");
    assert(exe_path.has_value());
    assert(arena.load_pe32(*exe_path, err));
    assert(arena.image_base() == 0x00400000u);
    assert(arena.sections().size() >= 7);

    bool found_d3d9 = false, found_d3dx9 = false, found_dinput = false, found_steam_delay = false;
    for (const auto& imp : arena.imports()) {
        if (imp.dll_name == "d3d9.dll" && imp.func_name == "Direct3DCreate9") found_d3d9 = true;
        if (imp.dll_name == "d3dx9_43.dll" && imp.func_name == "D3DXAssembleShader") found_d3dx9 = true;
        if (imp.dll_name == "DINPUT8.dll" && imp.func_name == "DirectInput8Create") found_dinput = true;
        if (imp.dll_name == "steam_api.dll" && imp.delay_load) found_steam_delay = true;
    }
    assert(found_d3d9 && found_d3dx9 && found_dinput && found_steam_delay);

    const uint32_t alloc_va = arena.guest_heap_alloc(4096);
    assert(alloc_va >= 0x04000000u && arena.in_bounds(alloc_va, 4096));
    std::cout << "[PASS] GuestArena loaded ZWEI2PDX9.exe: EP=0x" << std::hex << arena.entry_point_va()
              << std::dec << " sections=" << arena.sections().size()
              << " imports=" << arena.imports().size() << "\n";

    // 3. Packs::bmp_load_iti on real RGB (0x378) and RGB+Alpha (0x379) game textures
    zweinx::packs::ItiImage iti_rgb;
    assert(zweinx::packs::bmp_load_iti(*vfs.resolve("chr\\obx0300.iti"), iti_rgb, false));
    assert(!iti_rgb.has_alpha && iti_rgb.width > 0 && iti_rgb.height > 0);
    assert(iti_rgb.rgb.size() == static_cast<size_t>(iti_rgb.width) * iti_rgb.height * 3);
    std::cout << "[PASS] BMPLoad RGB .iti (obx0300.iti): " << iti_rgb.width << "x" << iti_rgb.height << "\n";

    zweinx::packs::ItiImage iti_rgba;
    assert(zweinx::packs::bmp_load_iti(*vfs.resolve("eff\\ef_4032.iti"), iti_rgba, false));
    assert(iti_rgba.has_alpha && iti_rgba.width > 0 && iti_rgba.height > 0);
    assert(iti_rgba.rgb.size() == static_cast<size_t>(iti_rgba.width) * iti_rgba.height * 3);
    assert(iti_rgba.alpha_rgb.size() == static_cast<size_t>(iti_rgba.width) * iti_rgba.height * 3);
    std::cout << "[PASS] BMPLoad RGBA .iti (ef_4032.iti): " << iti_rgba.width << "x" << iti_rgba.height << "\n";

    // 4. Verify real data/SYS/*.mmv MV headers and Packs::Mmv3Decoder with real JPEG frames
    std::vector<uint8_t> mv_bytes;
    assert(vfs.read_file("SYS\\cation01.mmv", mv_bytes) && mv_bytes.size() > 8);
    assert(mv_bytes[0] == 'M' && mv_bytes[1] == 'V');
    const uint16_t mv_w = static_cast<uint16_t>(mv_bytes[2]) | (static_cast<uint16_t>(mv_bytes[3]) << 8);
    const uint16_t mv_h = static_cast<uint16_t>(mv_bytes[4]) | (static_cast<uint16_t>(mv_bytes[5]) << 8);
    assert(mv_w == 320 && mv_h == 240);
    std::cout << "[PASS] Real MV header verified (cation01.mmv: " << mv_w << "x" << mv_h << ")\n";

    // Build a real 2-frame MMV3 container from assets/icon.jpg and decode via Mmv3Decoder
    std::FILE* jpg_fp = std::fopen("assets/icon.jpg", "rb");
    assert(jpg_fp != nullptr);
    std::fseek(jpg_fp, 0, SEEK_END);
    const long jpg_sz = std::ftell(jpg_fp);
    std::fseek(jpg_fp, 0, SEEK_SET);
    std::vector<uint8_t> jpg_data(static_cast<size_t>(jpg_sz));
    assert(std::fread(jpg_data.data(), 1, jpg_data.size(), jpg_fp) == jpg_data.size());
    std::fclose(jpg_fp);

    const std::string mmv3_tmp = "/tmp/zweinx_mmv3_test.mmv";
    std::FILE* out_fp = std::fopen(mmv3_tmp.c_str(), "wb");
    assert(out_fp != nullptr);
    auto write_u32 = [&](uint32_t v) {
        uint8_t b[4] = {
            static_cast<uint8_t>(v & 0xffu),
            static_cast<uint8_t>((v >> 8) & 0xffu),
            static_cast<uint8_t>((v >> 16) & 0xffu),
            static_cast<uint8_t>((v >> 24) & 0xffu),
        };
        std::fwrite(b, 1, 4, out_fp);
    };
    write_u32(0x33564d4du);
    write_u32(2u);
    const uint32_t next1 = 8u + 4u + static_cast<uint32_t>(jpg_data.size());
    write_u32(next1);
    std::fwrite(jpg_data.data(), 1, jpg_data.size(), out_fp);
    const uint32_t next2 = next1 + 4u + static_cast<uint32_t>(jpg_data.size());
    write_u32(next2);
    std::fwrite(jpg_data.data(), 1, jpg_data.size(), out_fp);
    write_u32(0u);
    std::fclose(out_fp);

    zweinx::packs::Mmv3Decoder mmv;
    assert(mmv.open(mmv3_tmp));
    zweinx::packs::Mmv3Frame frame;
    int decoded_frames = 0;
    while (mmv.decode_next_frame(frame)) {
        assert(frame.width == 256 && frame.height == 256);
        assert(frame.rgb565.size() == 256u * 256u);
        ++decoded_frames;
    }
    mmv.close();
    std::remove(mmv3_tmp.c_str());
    assert(decoded_frames == 2);
    std::cout << "[PASS] MMV3 decoded " << decoded_frames << " real MJPEG frames ("
              << frame.width << "x" << frame.height << " RGB565)\n";

    return 0;
}
