#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace ccls {
// A single checksummed LZ4 block keeps the source and its index consistent.
std::optional<std::string> compressCache(const std::string &content, const std::string &index);
std::optional<std::pair<std::string, std::string>> decompressCache(std::string_view blob);
}
