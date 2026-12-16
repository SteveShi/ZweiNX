#include "runtime/vfs.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace zweinx::runtime {
namespace fs = std::filesystem;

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
    root_dir_ = root_dir;
    std::error_code ec;
    if (!fs::exists(root_dir, ec) || !fs::is_directory(root_dir, ec)) {
        return false;
    }

    for (auto it = fs::recursive_directory_iterator(root_dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec)) {
            continue;
        }
        const auto rel = fs::relative(it->path(), root_dir, ec);
        if (ec) {
            continue;
        }
        index_.emplace(normalize_key(rel.generic_string()), it->path().string());
    }
    return !index_.empty();
}

std::optional<std::string> Vfs::resolve(const std::string& guest_rel_path) const {
    const std::string key = normalize_key(guest_rel_path);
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
