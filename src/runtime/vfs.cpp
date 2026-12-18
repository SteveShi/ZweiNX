#include "runtime/vfs.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

namespace zweinx::runtime {
namespace {

void walk_posix_dir(const std::string& full_dir,
                    const std::string& rel_prefix,
                    std::unordered_map<std::string, std::string>& index) {
    DIR* dir = ::opendir(full_dir.c_str());
    if (!dir) return;
    while (struct dirent* ent = ::readdir(dir)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        const std::string name = ent->d_name;
        const std::string full_path = (!full_dir.empty() && full_dir.back() == '/')
                                          ? (full_dir + name)
                                          : (full_dir + "/" + name);
        const std::string rel_path = rel_prefix.empty() ? name : (rel_prefix + "/" + name);

        bool is_dir = false;
        bool is_reg = false;
#if defined(DT_DIR) && defined(DT_REG)
        if (ent->d_type == DT_DIR) {
            is_dir = true;
        } else if (ent->d_type == DT_REG) {
            is_reg = true;
        } else
#endif
        {
            struct stat st{};
            if (::stat(full_path.c_str(), &st) == 0) {
                is_dir = S_ISDIR(st.st_mode);
                is_reg = S_ISREG(st.st_mode);
            }
        }

        if (is_dir) {
            walk_posix_dir(full_path, rel_path, index);
        } else if (is_reg) {
            index.emplace(Vfs::normalize_key(rel_path), full_path);
        }
    }
    ::closedir(dir);
}

} // namespace

std::string Vfs::normalize_key(const std::string& path) {
    std::string raw;
    raw.reserve(path.size());
    for (char ch : path) {
        if (ch == '\\') ch = '/';
        raw.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < raw.size()) {
        while (i < raw.size() && raw[i] == '/') ++i;
        size_t j = i;
        while (j < raw.size() && raw[j] != '/') ++j;
        if (j > i) {
            std::string seg = raw.substr(i, j - i);
            if (seg == ".") {
                // skip
            } else if (seg == "..") {
                if (!parts.empty()) parts.pop_back();
            } else {
                parts.push_back(std::move(seg));
            }
        }
        i = j;
    }
    std::string out;
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k > 0) out.push_back('/');
        out += parts[k];
    }
    return out;
}

bool Vfs::mount_directory(const std::string& root_dir) {
    index_.clear();
    miss_cache_.clear();
    dir_cache_.clear();
    root_dir_ = root_dir;
    lazy_mode_ = false;
    walk_posix_dir(root_dir, "", index_);
    return !index_.empty();
}

bool Vfs::mount_directory_lazy(const std::string& root_dir) {
    index_.clear();
    miss_cache_.clear();
    dir_cache_.clear();
    root_dir_ = root_dir;
    lazy_mode_ = true;
    DIR* dir = ::opendir(root_dir.c_str());
    if (!dir) return false;
    ::closedir(dir);
    return true;
}

const std::unordered_map<std::string, Vfs::DirEntry>& Vfs::load_dir_entries(const std::string& dir_path) const {
    auto it = dir_cache_.find(dir_path);
    if (it != dir_cache_.end()) return it->second;
    auto& entries = dir_cache_[dir_path];
    DIR* dir = ::opendir(dir_path.c_str());
    if (!dir) return entries;
    while (struct dirent* ent = ::readdir(dir)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        const std::string name = ent->d_name;
        std::string lower = name;
        for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        bool is_dir = false;
#if defined(DT_DIR) && defined(DT_REG)
        if (ent->d_type == DT_DIR) {
            is_dir = true;
        } else if (ent->d_type == DT_REG) {
            is_dir = false;
        } else
#endif
        {
            const std::string full = (!dir_path.empty() && dir_path.back() == '/')
                                         ? (dir_path + name)
                                         : (dir_path + "/" + name);
            struct stat st{};
            if (::stat(full.c_str(), &st) == 0) is_dir = S_ISDIR(st.st_mode);
        }
        entries.emplace(std::move(lower), DirEntry{name, is_dir});
    }
    ::closedir(dir);
    return entries;
}

std::optional<std::string> Vfs::resolve_lazy_key(const std::string& key) const {
    if (key.empty()) return std::nullopt;
    auto hit = index_.find(key);
    if (hit != index_.end()) return hit->second;
    if (miss_cache_.count(key)) return std::nullopt;

    std::string cur = root_dir_;
    size_t pos = 0;
    while (pos < key.size()) {
        size_t slash = key.find('/', pos);
        const bool is_last = (slash == std::string::npos);
        const std::string seg = is_last ? key.substr(pos) : key.substr(pos, slash - pos);
        const auto& entries = load_dir_entries(cur);
        auto eit = entries.find(seg);
        if (eit == entries.end() || (!is_last && !eit->second.is_dir)) {
            miss_cache_[key] = true;
            return std::nullopt;
        }
        if (!cur.empty() && cur.back() != '/') cur.push_back('/');
        cur += eit->second.actual_name;
        if (is_last) {
            if (eit->second.is_dir) {
                miss_cache_[key] = true;
                return std::nullopt;
            }
            index_.emplace(key, cur);
            return cur;
        }
        pos = slash + 1;
    }
    miss_cache_[key] = true;
    return std::nullopt;
}

std::optional<std::string> Vfs::resolve(const std::string& guest_rel_path) const {
    const std::string key = normalize_key(guest_rel_path);
    if (lazy_mode_) {
        if (auto p = resolve_lazy_key(key)) return p;
        if (key.rfind("data/", 0) != 0) {
            if (auto p = resolve_lazy_key("data/" + key)) return p;
        }
        return std::nullopt;
    }
    auto it = index_.find(key);
    if (it != index_.end()) {
        return it->second;
    }
    if (key.rfind("data/", 0) != 0) {
        it = index_.find("data/" + key);
        if (it != index_.end()) {
            return it->second;
        }
    }
    return std::nullopt;
}

bool Vfs::read_file(const std::string& guest_rel_path, std::vector<uint8_t>& out) const {
    const auto resolved = resolve(guest_rel_path);
    if (!resolved) {
        return false;
    }
    std::ifstream ifs(*resolved, std::ios::binary | std::ios::ate);
    if (!ifs) {
        return false;
    }
    const auto sz = static_cast<size_t>(ifs.tellg());
    ifs.seekg(0);
    out.resize(sz);
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sz)));
}

bool Vfs::load_zwei2_def(Zwei2Config& cfg_out) const {
    std::vector<uint8_t> bytes;
    if (!read_file("bin\\Zwei2.def", bytes)) {
        return false;
    }
    std::istringstream iss(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line[0] == '[' || line[0] == ';') {
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);
        int32_t iv = 0;
        try {
            iv = std::stoi(v);
        } catch (...) {
            continue;
        }
        cfg_out.raw_values[k] = iv;
        if (k == "RESOLUTION_W") cfg_out.resolution_w = static_cast<uint32_t>(iv);
        else if (k == "RESOLUTION_H") cfg_out.resolution_h = static_cast<uint32_t>(iv);
        else if (k == "GAMEFPS") cfg_out.game_fps = static_cast<uint32_t>(iv);
        else if (k == "GAMELANG") cfg_out.game_lang = static_cast<uint32_t>(iv);
        else if (k == "VOICELANG") cfg_out.voice_lang = static_cast<uint32_t>(iv);
        else if (k == "HDFONTS") cfg_out.hd_fonts = static_cast<uint32_t>(iv);
        else if (k == "HDASSETS") cfg_out.hd_assets = static_cast<uint32_t>(iv);
        else if (k == "SHADOW") cfg_out.shadow = static_cast<uint32_t>(iv);
        else if (k == "BLUR") cfg_out.blur = static_cast<uint32_t>(iv);
        else if (k == "DOF") cfg_out.dof = static_cast<uint32_t>(iv);
    }
    return true;
}

} // namespace zweinx::runtime
