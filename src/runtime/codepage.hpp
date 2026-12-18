#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace zweinx::runtime {

std::vector<uint16_t> mb_to_utf16(uint32_t codepage, const uint8_t* src, size_t len, uint32_t default_cp = 936);
std::string utf16_to_mb(uint32_t codepage, const uint16_t* src, size_t len, uint32_t default_cp = 936,
                        char default_ch = '?', bool* used_default = nullptr);
std::string utf16_to_utf8(const std::u16string& ws);

} // namespace zweinx::runtime
