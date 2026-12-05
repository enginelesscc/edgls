// Copyright 2026 edgls Authors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "lsp.hh"

#include <memory>
#include <functional>
#include "hover_preprocessor.hh"

namespace ccls {
constexpr int previewKeyword =
    int(SymbolKind::FirstNonStandard) + int(SymbolKind::LastExtension) - int(SymbolKind::FirstExtension) + 1;

constexpr int previewMacro = int(SymbolKind::FirstNonStandard) + int(SymbolKind::Macro) - int(SymbolKind::FirstExtension);

struct PreviewToken {
  lsRange range;
  int kind;
  int declaration = -1;
  unsigned offset = 0, bytes = 0;
};

struct PreviewDeclaration {
  lsRange range;
  std::string spelling;
  std::string definitionUri;
  std::optional<Location> typeDefinition;
  unsigned offset = ~0u;
};

// A revision of an open editor buffer. Only EDG writes the persistent project index.
struct SyntaxPreview {
  std::string path;
  uint64_t revision;
  uint64_t projectRevision = 0;
  ScalarAnalysis scalars;
  // Byte ranges in the original buffer of ordinary single-line comments.
  std::vector<std::pair<unsigned, unsigned>> lineComments;
  std::vector<PreviewToken> tokens;
  std::vector<PreviewDeclaration> declarations;
  const PreviewToken *at(Position p) const;
};

struct HoverQueries {
  std::function<std::vector<Position>()> take;
  std::function<void(std::shared_ptr<SyntaxPreview>)> publish;
};
void primeSyntaxPreview();
std::shared_ptr<SyntaxPreview> buildSyntaxPreview(const std::string &path, uint64_t revision, const std::string &source,
                                                  const std::vector<const char *> &command, uint64_t projectRevision,
                                                  const std::vector<std::pair<std::string, std::string>> &dirtyFiles,
                                                  bool fresh, bool &needsFresh, bool scalarOnly = false, const HoverQueries *queries = nullptr);
} // namespace ccls
