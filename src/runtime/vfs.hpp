#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace zweinx::runtime {

struct Zwei2Config {
    uint32_t resolution_w = 1280;
    uint32_t resolution_h = 720;
    uint32_t game_fps = 60;
    uint32_t game_lang = 1;
    uint32_t voice_lang = 0;
    uint32_t hd_fonts = 1;
    uint32_t hd_assets = 1;
    uint32_t shadow = 3;
    uint32_t blur = 1;
    uint32_t dof = 1;
    std::unordered_map<std::string, int32_t> raw_values;
};

class Vfs {
public:
    bool mount_directory(const std::string& root_dir);
    bool mount_directory_lazy(const std::string& root_dir);
    size_t indexed_file_count() const { return index_.size(); }

    std::optional<std::string> resolve(const std::string& guest_rel_path) const;
    bool read_file(const std::string& guest_rel_path, std::vector<uint8_t>& out) const;
    bool load_zwei2_def(Zwei2Config& cfg_out) const;

    static std::string normalize_key(const std::string& path);

private:
    struct DirEntry {
        std::string actual_name;
        bool is_dir = false;
    };
    const std::unordered_map<std::string, DirEntry>& load_dir_entries(const std::string& dir_path) const;
    std::optional<std::string> resolve_lazy_key(const std::string& key) const;

    std::string root_dir_;
    bool lazy_mode_ = false;
    mutable std::unordered_map<std::string, std::string> index_;
    mutable std::unordered_map<std::string, bool> miss_cache_;
    mutable std::unordered_map<std::string, std::unordered_map<std::string, DirEntry>> dir_cache_;
};

} // namespace zweinx::runtime
