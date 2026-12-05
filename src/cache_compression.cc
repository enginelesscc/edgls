#include "cache_compression.hh"

#include "lz4/lib/lz4.h"
#include "lz4/lib/xxhash.h"

#include <climits>
#include <cstdint>
#include <cstring>

namespace ccls {
namespace {
constexpr char magic[] = "EDGLZ4\x01";
constexpr size_t header_size = 8 + 4 + 4 + 8;
constexpr size_t max_size = 512 * 1024 * 1024;

template <typename T> void append(std::string &out, T n) {
  out.append(reinterpret_cast<const char *>(&n), sizeof(n));
}
template <typename T> T read(const char *p) {
  T n;
  std::memcpy(&n, p, sizeof(n));
  return n;
}
} // namespace

std::optional<std::string> compressCache(const std::string &content, const std::string &index) {
  if (content.size() > max_size || index.size() > max_size - content.size())
    return {};
  std::string input = content + index;
  int bound = LZ4_compressBound(int(input.size()));
  if (!bound)
    return {};
  std::string result(magic, 8);
  append(result, uint32_t(input.size()));
  append(result, uint32_t(content.size()));
  append(result, XXH64(input.data(), input.size(), 0));
  result.resize(header_size + bound);
  int size = LZ4_compress_default(input.data(), result.data() + header_size, int(input.size()), bound);
  if (size <= 0)
    return {};
  result.resize(header_size + size);
  return result;
}

std::optional<std::pair<std::string, std::string>> decompressCache(std::string_view blob) {
  if (blob.size() < header_size || std::memcmp(blob.data(), magic, 8) || blob.size() - header_size > INT_MAX)
    return {};
  uint32_t size = read<uint32_t>(blob.data() + 8);
  uint32_t content_size = read<uint32_t>(blob.data() + 12);
  if (size > max_size || content_size > size)
    return {};
  std::string data(size, '\0');
  int n = LZ4_decompress_safe(blob.data() + header_size, data.data(), int(blob.size() - header_size), int(size));
  if (n != int(size) || XXH64(data.data(), data.size(), 0) != read<uint64_t>(blob.data() + 16))
    return {};
  return std::make_pair(data.substr(0, content_size), data.substr(content_size));
}
} // namespace ccls
