#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace zweinx::runtime {

struct PeSectionInfo {
    std::string name;
    uint32_t virtual_address = 0;
    uint32_t virtual_size = 0;
    uint32_t raw_size = 0;
    uint32_t characteristics = 0;
};

struct PeImportEntry {
    std::string dll_name;
    std::string func_name;
    uint16_t ordinal = 0;
    bool by_ordinal = false;
    bool delay_load = false;
    uint32_t iat_va = 0;
};

class GuestArena {
public:
    static constexpr uint32_t kArenaBase = 0x00400000;
    static constexpr uint32_t kArenaSize = 1024u * 1024u * 1024u;
    static constexpr uint32_t kHeapLimit = 0x3F000000;
    static constexpr uint32_t kStackTop  = 0x3FC00000;
    static constexpr uint32_t kTebBase   = 0x3FE00000;

    GuestArena();

    bool load_pe32(const std::string& exe_path, std::string& err_out);

    bool in_bounds(uint32_t va, size_t len) const;
    uint8_t* ptr(uint32_t va);
    const uint8_t* ptr(uint32_t va) const;

    uint32_t image_base() const { return image_base_; }
    uint32_t entry_point_va() const { return entry_point_va_; }
    uint32_t image_size() const { return image_size_; }
    uint32_t guest_heap_alloc(uint32_t bytes, uint32_t align = 16);
    bool guest_heap_free(uint32_t va);
    uint32_t guest_heap_size(uint32_t va) const;
    uint32_t heap_used_bytes() const { return heap_used_bytes_; }

    const std::vector<PeSectionInfo>& sections() const { return sections_; }
    const std::vector<PeImportEntry>& imports() const { return imports_; }

private:
    void reset_heap(uint32_t base_va);

    struct HeapBlock {
        uint32_t alloc_sz = 0;
        uint32_t req_sz = 0;
    };

    std::vector<uint8_t> mem_;
    uint32_t image_base_ = kArenaBase;
    uint32_t entry_point_va_ = 0;
    uint32_t image_size_ = 0;
    uint32_t heap_base_ = 0x04000000;
    uint32_t heap_used_bytes_ = 0;
    std::map<uint32_t, uint32_t> free_blocks_;
    std::unordered_map<uint32_t, HeapBlock> alloc_blocks_;
    std::vector<PeSectionInfo> sections_;
    std::vector<PeImportEntry> imports_;
};

} // namespace zweinx::runtime
