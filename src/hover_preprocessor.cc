// SPDX-License-Identifier: Apache-2.0
#include "hover_preprocessor.hh"
#include "log.hh"

#include <clang/AST/Expr.h>
#include <clang/Basic/FileManager.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendActions.h>
#include <clang/Lex/LiteralSupport.h>
#include <clang/Lex/MacroInfo.h>
#include <clang/Lex/PPCallbacks.h>
#include <clang/Lex/Preprocessor.h>
#include <clang/Sema/Sema.h>
#include <clang/Tooling/Tooling.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <map>

namespace ccls {
namespace {
using namespace clang;
struct SpelledToken {
  tok::TokenKind kind;
  unsigned offset;
  bool expanded;
  Token token{};
};

const char *scalarName(tok::TokenKind kind) {
  switch (kind) {
  case tok::kw_bool:
    return "bool";
  case tok::kw_char:
    return "char";
  case tok::kw_char8_t:
    return "char8_t";
  case tok::kw_char16_t:
    return "char16_t";
  case tok::kw_char32_t:
    return "char32_t";
  case tok::kw_wchar_t:
    return "wchar_t";
  case tok::kw_short:
    return "short";
  case tok::kw_int:
    return "int";
  case tok::kw_signed:
    return "int";
  case tok::kw_unsigned:
    return "unsigned int";
  case tok::kw_long:
    return "long";
  case tok::kw_float:
    return "float";
  case tok::kw_double:
    return "double";
  default:
    return nullptr;
  }
}

struct MacroReads {
  std::string file, type;
  unsigned offset = 0;
  bool eligible = true;
  std::vector<unsigned> sites;
};

class ExpansionReads final : public PPCallbacks {
  Preprocessor &pp;
  std::unordered_map<const MacroInfo *, MacroReads> &reads;
  const std::vector<std::pair<std::string, std::string_view>> &buffers;

  MacroReads *track(const MacroInfo *macro) {
    if (!macro || macro->isFunctionLike() || macro->getNumTokens() != 1)
      return nullptr;
    const Token &replacement = macro->tokens().front();
    if (!scalarName(replacement.getKind()) || !replacement.getLocation().isFileID())
      return nullptr;
    auto &sm = pp.getSourceManager();
    auto file = sm.getFilename(replacement.getLocation());
    if (std::none_of(buffers.begin(), buffers.end(), [&](const auto &buffer) {
#ifdef _WIN32
          return file.equals_insensitive(buffer.first);
#else
          return file == buffer.first;
#endif
        }))
      return nullptr;
    auto [it, inserted] = reads.try_emplace(macro);
    if (inserted) {
      auto &read = it->second;
      read.file = file.str();
      std::replace(read.file.begin(), read.file.end(), '\\', '/');
      read.offset = sm.getFileOffset(replacement.getLocation());
      read.type = pp.getSpelling(replacement);
    }
    return &it->second;
  }

public:
  ExpansionReads(Preprocessor &pp, decltype(reads) reads, decltype(buffers) buffers)
      : pp(pp), reads(reads), buffers(buffers) {}
  void MacroDefined(const Token &, const MacroDirective *directive) override { track(directive->getMacroInfo()); }
  void MacroExpands(const Token &name, const MacroDefinition &definition, SourceRange, const MacroArgs *) override {
    auto *entry = track(definition.getMacroInfo());
    if (!entry)
      return;
    auto &read = *entry;
    auto &sm = pp.getSourceManager();
    auto loc = name.getLocation();
    if (!read.eligible)
      return;
    if (loc.isMacroID() || !sm.isWrittenInMainFile(loc)) {
      read.eligible = false;
      return;
    }
    // A replacement keyword may itself have a macro definition at this use.
    // In that case the replacement has to run through the preprocessor again.
    for (auto k : {"bool", "char", "char8_t", "char16_t", "char32_t", "wchar_t", "short", "int", "signed", "unsigned",
                   "long", "float", "double"})
      if (pp.isMacroDefined(k)) {
        read.eligible = false;
        return;
      }
    read.sites.push_back(sm.getFileOffset(loc));
  }
};
// Use the actual project preprocessor, including the native PCH. Only derive
// types fixed by the language for a closed scalar initializer. All names,
// overloads, template instantiations and dependent expressions go to Sema.
class ScalarAction final : public SyntaxOnlyAction {
  ScalarAnalysis &out;

public:
  const std::vector<std::pair<std::string, std::string_view>> &buffers;
  ScalarAction(ScalarAnalysis &out, decltype(buffers) buffers) : out(out), buffers(buffers) {}
  void ExecuteAction() override {
    auto &pp = getCompilerInstance().getPreprocessor();
    if (!pp.getLangOpts().CPlusPlus)
      return;
    auto &sm = pp.getSourceManager();
    const auto main = sm.getMainFileID();
    std::vector<SpelledToken> code;
    Token t;
    std::unordered_map<const MacroInfo *, MacroReads> reads;
    pp.addPPCallbacks(std::make_unique<ExpansionReads>(pp, reads, buffers));
    pp.EnterMainSourceFile();
    while (true) {
      pp.Lex(t);
      if (t.is(tok::eof))
        break;
      auto loc = sm.getExpansionLoc(t.getLocation());
      if (sm.getFileID(loc) == main)
        code.push_back({t.getKind(), sm.getFileOffset(loc), t.getLocation().isMacroID(), t});
      else if (!code.empty() && code.back().kind != tok::unknown)
        code.push_back({tok::unknown, 0, false});
    }
    std::unordered_map<unsigned, unsigned> castToDeclaration;
    for (size_t i = 1; i + 4 < code.size(); ++i) {
      if (code[i].kind != tok::kw_auto || code[i + 1].kind != tok::identifier || code[i + 1].expanded ||
          code[i + 2].kind != tok::equal)
        continue;
      size_t start = i;
      bool isConst = code[i - 1].kind == tok::kw_const;
      if (isConst)
        --start;
      if (!start || (code[start - 1].kind != tok::l_brace && code[start - 1].kind != tok::semi))
        continue;
      size_t j = i + 3;
      std::string literalType;
      auto numericType = [&](const Token &token) -> std::string {
        auto spelling = pp.getSpelling(token);
        NumericLiteralParser parsed(spelling, token.getLocation(), sm, pp.getLangOpts(), pp.getTargetInfo(),
                                    pp.getDiagnostics());
        if (parsed.hadError || parsed.hasUDSuffix() || parsed.isImaginary)
          return {};
        auto &ci = getCompilerInstance();
        if (!ci.hasSema())
          ci.createSema(TU_Complete, nullptr);
        auto expression = ci.getSema().ActOnNumericConstant(token);
        return expression.isUsable() ? expression.get()->getType().getAsString() : std::string();
      };
      const char *type = scalarName(code[j].kind);
      if (type) {
        if (++j >= code.size() || (code[j].kind != tok::l_paren && code[j].kind != tok::l_brace))
          continue;
        auto close = code[j++].kind == tok::l_paren ? tok::r_paren : tok::r_brace;
        if (j < code.size() && code[j].kind == tok::numeric_constant) {
          if (numericType(code[j].token).empty())
            continue;
          // A braced conversion can narrow for a different replacement type.
          if (close == tok::r_brace && pp.getSpelling(code[j].token) != "0")
            continue;
          ++j;
        } else if (j < code.size() && (code[j].kind == tok::kw_true || code[j].kind == tok::kw_false))
          ++j;
        if (j >= code.size() || code[j++].kind != close)
          continue;
      } else if (code[j].kind == tok::kw_true || code[j].kind == tok::kw_false) {
        type = "bool";
        ++j;
      } else if (code[j].kind == tok::numeric_constant) {
        literalType = numericType(code[j++].token);
        if (literalType.empty())
          continue;
        type = literalType.c_str();
      } else
        continue;
      if (j < code.size() && code[j].kind == tok::semi) {
        out.types[code[i + 1].offset] = (isConst ? std::string("const ") : std::string()) + type;
        out.bindings[code[i + 1].offset] = code[i + 1].offset;
        // A straight-line block with a compiler-bound local needs no name
        // lookup outside the block. Stop at scope changes or macro-written uses.
        for (size_t k = j + 1; k < code.size(); ++k) {
          auto &use = code[k];
          if (use.kind == tok::l_brace || use.kind == tok::r_brace || use.kind == tok::unknown ||
              use.kind == tok::l_square || use.kind == tok::kw_using)
            break;
          if (use.kind == tok::identifier && use.token.getIdentifierInfo() == code[i + 1].token.getIdentifierInfo()) {
            auto prior = code[k - 1].kind;
            if (use.expanded || prior == tok::coloncolon || prior == tok::period || prior == tok::arrow)
              continue;
            out.bindings[use.offset] = code[i + 1].offset;
          }
        }
        if (code[i + 3].expanded && scalarName(code[i + 3].kind))
          castToDeclaration[code[i + 3].offset] = code[i + 1].offset;
      }
    }
    // A non-guarded file may define the same directive more than once.
    // Every execution must qualify before the physical edit can be replayed.
    using Site = std::pair<std::string, unsigned>;
    std::map<Site, std::optional<ScalarMacro>> bySite;
    for (auto &[macro, read] : reads) {
      auto [it, inserted] = bySite.try_emplace({read.file, read.offset});
      if (!inserted && !it->second)
        continue;
      if (!read.eligible) {
        it->second.reset();
        continue;
      }
      ScalarMacro proof{std::move(read.file), read.offset, std::move(read.type)};
      for (unsigned site : read.sites) {
        auto matched = castToDeclaration.find(site);
        if (matched == castToDeclaration.end())
          break;
        proof.declarations.push_back(matched->second);
      }
      if (proof.declarations.size() != read.sites.size())
        it->second.reset();
      else if (inserted)
        it->second = std::move(proof);
      else {
        auto &all = it->second->declarations;
        all.insert(all.end(), proof.declarations.begin(), proof.declarations.end());
      }
    }
    for (auto &[site, proof] : bySite)
      if (proof)
        out.macros.push_back(std::move(*proof));
  }
};
} // namespace

ScalarAnalysis preprocessScalarHovers(const std::string &path, const std::vector<const char *> &args,
                                      const std::vector<std::pair<std::string, std::string_view>> &buffers) {
  ScalarAnalysis result;
  auto fs = llvm::makeIntrusiveRefCnt<llvm::vfs::OverlayFileSystem>(llvm::vfs::getRealFileSystem());
  auto memory = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
  for (const auto &[name, contents] : buffers)
    memory->addFile(name, 0, llvm::MemoryBuffer::getMemBufferCopy(contents, name));
  fs->pushOverlay(memory);
  auto files = llvm::makeIntrusiveRefCnt<clang::FileManager>(clang::FileSystemOptions{}, fs);
  std::vector<std::string> command(args.begin(), args.end());
  command.push_back("-fsyntax-only");
  command.push_back(path);
  struct Diagnostics : clang::DiagnosticConsumer {
    void HandleDiagnostic(clang::DiagnosticsEngine::Level level, const clang::Diagnostic &info) override {
      clang::DiagnosticConsumer::HandleDiagnostic(level, info);
      if (level >= clang::DiagnosticsEngine::Error) {
        llvm::SmallString<160> text;
        info.FormatDiagnostic(text);
        LOG_V(1) << "focused compiler: " << text.c_str();
      }
    }
  } diagnostics;
  clang::tooling::ToolInvocation invocation(std::move(command), std::make_unique<ScalarAction>(result, buffers),
                                            files.get());
  invocation.setDiagnosticConsumer(&diagnostics);
  if (!invocation.run())
    return {};
  return result;
}
} // namespace ccls
