#include "runtime/guest_arena.hpp"

#include <cstring>
#include <fstream>

namespace zweinx::runtime {
namespace {

uint16_t le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

std::string read_cstr(const GuestArena& arena, uint32_t va) {
    std::string out;
    for (uint32_t i = 0; i < 256; ++i) {
        if (!arena.in_bounds(va + i, 1)) {
            break;
        }
        const char ch = static_cast<char>(*arena.ptr(va + i));
        if (ch == '\0') {
            break;
        }
        out.push_back(ch);
    }
    return out;
}

} // namespace

GuestArena::GuestArena() : mem_(kArenaSize, 0) {}

bool GuestArena::in_bounds(uint32_t va, size_t len) const {
    if (va < kArenaBase) {
        return false;
    }
    const uint64_t off = static_cast<uint64_t>(va - kArenaBase);
    return off + len <= mem_.size();
}

uint8_t* GuestArena::ptr(uint32_t va) {
    return in_bounds(va, 1) ? mem_.data() + (va - kArenaBase) : nullptr;
}

const uint8_t* GuestArena::ptr(uint32_t va) const {
    return in_bounds(va, 1) ? mem_.data() + (va - kArenaBase) : nullptr;
}

uint32_t GuestArena::guest_heap_alloc(uint32_t bytes, uint32_t align) {
    const uint32_t mask = align > 1 ? (align - 1) : 0;
    const uint32_t aligned = (heap_cursor_ + mask) & ~mask;
    if (static_cast<uint64_t>(aligned) + bytes > kHeapLimit || !in_bounds(aligned, bytes)) {
        return 0;
    }
    heap_cursor_ = aligned + bytes;
    return aligned;
}

bool GuestArena::load_pe32(const std::string& exe_path, std::string& err_out) {
    std::ifstream ifs(exe_path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        err_out = "Cannot open PE file: " + exe_path;
        return false;
    }
    const auto sz = static_cast<size_t>(ifs.tellg());
    ifs.seekg(0);
    std::vector<uint8_t> raw(sz);
    if (!ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(sz))) {
        err_out = "Cannot read PE file bytes";
        return false;
    }

    if (raw.size() < 0x100 || raw[0] != 'M' || raw[1] != 'Z') {
        err_out = "Invalid MZ header";
        return false;
    }
    const uint32_t pe_off = le32(raw.data() + 0x3c);
    if (pe_off + 24 > raw.size() || std::memcmp(raw.data() + pe_off, "PE\0\0", 4) != 0) {
        err_out = "Invalid PE signature";
        return false;
    }

    const uint16_t machine = le16(raw.data() + pe_off + 4);
    const uint16_t num_sec = le16(raw.data() + pe_off + 6);
    const uint16_t opt_sz = le16(raw.data() + pe_off + 20);
    if (machine != 0x014c) {
        err_out = "Expected x86 PE32 machine 0x014c";
        return false;
    }

    const size_t opt_off = pe_off + 24;
    if (opt_off + opt_sz > raw.size() || le16(raw.data() + opt_off) != 0x010b) {
        err_out = "Invalid PE32 optional header";
        return false;
    }

    const uint32_t ep_rva = le32(raw.data() + opt_off + 16);
    image_base_ = le32(raw.data() + opt_off + 28);
    image_size_ = le32(raw.data() + opt_off + 56);
    const uint32_t hdr_sz = le32(raw.data() + opt_off + 60);
    entry_point_va_ = image_base_ + ep_rva;

    if (image_base_ != kArenaBase || !in_bounds(image_base_, image_size_)) {
        err_out = "PE image exceeds 32-bit guest arena";
        return false;
    }

    std::fill(mem_.begin(), mem_.end(), 0);
    sections_.clear();
    imports_.clear();

    const size_t copy_hdr = std::min<size_t>(hdr_sz, raw.size());
    std::memcpy(ptr(image_base_), raw.data(), copy_hdr);

    const size_t sec_table = opt_off + opt_sz;
    for (uint16_t i = 0; i < num_sec; ++i) {
        const size_t o = sec_table + static_cast<size_t>(i) * 40;
        if (o + 40 > raw.size()) {
            break;
        }
        char name_buf[9]{};
        std::memcpy(name_buf, raw.data() + o, 8);
        const uint32_t vsz = le32(raw.data() + o + 8);
        const uint32_t vaddr = le32(raw.data() + o + 12);
        const uint32_t rsz = le32(raw.data() + o + 16);
        const uint32_t rptr = le32(raw.data() + o + 20);
        const uint32_t chars = le32(raw.data() + o + 36);

        const uint32_t dst_va = image_base_ + vaddr;
        if (rsz > 0 && rptr + rsz <= raw.size() && in_bounds(dst_va, rsz)) {
            std::memcpy(ptr(dst_va), raw.data() + rptr, rsz);
        }
        sections_.push_back(PeSectionInfo{name_buf, dst_va, vsz, rsz, chars});
    }

    // Standard Import Directory (entry 1)
    const uint32_t imp_rva = le32(raw.data() + opt_off + 96 + 8);
    if (imp_rva != 0 && in_bounds(image_base_ + imp_rva, 20)) {
        uint32_t desc_va = image_base_ + imp_rva;
        while (in_bounds(desc_va, 20)) {
            const uint32_t ilt_rva = le32(ptr(desc_va));
            const uint32_t name_rva = le32(ptr(desc_va + 12));
            const uint32_t iat_rva = le32(ptr(desc_va + 16));
            if (ilt_rva == 0 && name_rva == 0 && iat_rva == 0) {
                break;
            }
            const std::string dll = read_cstr(*this, image_base_ + name_rva);
            uint32_t thunk_rva = ilt_rva != 0 ? ilt_rva : iat_rva;
            uint32_t slot_va = image_base_ + iat_rva;
            while (in_bounds(image_base_ + thunk_rva, 4)) {
                const uint32_t val = le32(ptr(image_base_ + thunk_rva));
                if (val == 0) {
                    break;
                }
                PeImportEntry e;
                e.dll_name = dll;
                e.iat_va = slot_va;
                if (val & 0x80000000u) {
                    e.by_ordinal = true;
                    e.ordinal = static_cast<uint16_t>(val & 0xffffu);
                } else {
                    e.func_name = read_cstr(*this, image_base_ + val + 2);
                }
                imports_.push_back(std::move(e));
                thunk_rva += 4;
                slot_va += 4;
            }
            desc_va += 20;
        }
    }

    // Delay-Load Import Directory (entry 13)
    const uint32_t dly_rva = le32(raw.data() + opt_off + 96 + 13 * 8);
    if (dly_rva != 0 && in_bounds(image_base_ + dly_rva, 32)) {
        uint32_t desc_va = image_base_ + dly_rva;
        while (in_bounds(desc_va, 32)) {
            const uint32_t attrs = le32(ptr(desc_va));
            const uint32_t name_ref = le32(ptr(desc_va + 4));
            const uint32_t iat_ref = le32(ptr(desc_va + 12));
            const uint32_t int_ref = le32(ptr(desc_va + 16));
            if (name_ref == 0 && int_ref == 0) {
                break;
            }
            const bool is_rva = (attrs & 1u) != 0;
            const uint32_t name_va = is_rva ? image_base_ + name_ref : name_ref;
            uint32_t int_va = is_rva ? image_base_ + int_ref : int_ref;
            uint32_t slot_va = is_rva ? image_base_ + iat_ref : iat_ref;
            const std::string dll = read_cstr(*this, name_va);
            while (in_bounds(int_va, 4)) {
                const uint32_t val = le32(ptr(int_va));
                if (val == 0) {
                    break;
                }
                PeImportEntry e;
                e.dll_name = dll;
                e.delay_load = true;
                e.iat_va = slot_va;
                if (val & 0x80000000u) {
                    e.by_ordinal = true;
                    e.ordinal = static_cast<uint16_t>(val & 0xffffu);
                } else {
                    const uint32_t hint_va = is_rva ? image_base_ + val : val;
                    e.func_name = read_cstr(*this, hint_va + 2);
                }
                imports_.push_back(std::move(e));
                int_va += 4;
                slot_va += 4;
            }
            desc_va += 32;
        }
    }

    heap_cursor_ = (image_base_ + image_size_ + 0xffffu) & ~0xffffu;
    if (heap_cursor_ < 0x04000000u) {
        heap_cursor_ = 0x04000000u;
    }
    return true;
}

} // namespace zweinx::runtime
