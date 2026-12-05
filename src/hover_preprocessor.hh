// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ccls {
// Byte offsets of active scalar declarations in the main file and their deduced types.
using ScalarHovers = std::unordered_map<unsigned, std::string>;
struct ScalarMacro {
  std::string file;
  unsigned offset;
  std::string replacement;
  std::vector<unsigned> declarations;
};

struct ScalarAnalysis {
  ScalarHovers types;
  std::unordered_map<unsigned, unsigned> bindings;
  std::vector<ScalarMacro> macros;
};
ScalarAnalysis preprocessScalarHovers(const std::string &path, const std::vector<const char *> &args,
                                      const std::vector<std::pair<std::string, std::string_view>> &buffers);
} // namespace ccls
