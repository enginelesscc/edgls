// Copyright 2026 edgls Authors
// SPDX-License-Identifier: Apache-2.0

#include "syntax_preview.hh"
#include "hover_preprocessor.hh"
#include "log.hh"
#include "message_handler.hh"
#include "project.hh"
#include "working_files.hh"
#include "utils.hh"
#include <llvm/Support/Path.h>
#include <llvm/Support/FileSystem.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstring>
#include <llvm/ADT/StringRef.h>
#include <unordered_map>

#ifdef EDGLS_SYNTAX_LIBRARY
#include <clang-c/Index.h>
#include <llvm/Support/DynamicLibrary.h>
#endif

namespace ccls {
const PreviewToken *SyntaxPreview::at(Position p) const {
  auto it = std::lower_bound(tokens.begin(), tokens.end(), p,
                             [](const PreviewToken &t, Position p) { return t.range.end <= p; });
  return it != tokens.end() && it->range.start <= p ? &*it : nullptr;
}

#ifdef EDGLS_SYNTAX_LIBRARY
namespace {
// Load the optional compiler when a staged editor session starts.
// clang-format off
#define PREVIEW_API(F) \
  F(createIndex) F(disposeIndex) F(parseTranslationUnit2) F(disposeTranslationUnit) \
  F(getFile) F(getLocationForOffset) F(getRange) F(tokenize) \
  F(disposeTokens) F(annotateTokens) F(getTokenKind) F(getTokenExtent) \
  F(getRangeStart) F(getRangeEnd) F(getFileLocation) F(getCursorReferenced) \
  F(getCursor) F(getCursorLocation) F(getCursorSemanticParent) F(getCursorExtent) F(getCursorSpelling) \
  F(getCString) F(disposeString) F(parseTranslationUnit2FullArgv) F(getNumDiagnostics) \
  F(getDiagnostic) F(getDiagnosticSeverity) F(disposeDiagnostic) F(getCursorDefinition) \
  F(getCursorType) F(getTypeDeclaration) F(getCanonicalType) F(getPointeeType) \
  F(getTypeSpelling) F(getFileContents) F(getFileName) F(isInvalidDeclaration) F(createTranslationUnit2) \
  F(getTranslationUnitSpelling) F(codeCompleteAt) F(disposeCodeCompleteResults) F(codeCompleteGetContexts) F(getNumCompletionChunks) \
  F(getCompletionChunkKind) F(getCompletionChunkText) F(getCompletionPriority) F(getCompletionAvailability)
// clang-format on
struct ClangAPI {
#define FIELD(n) decltype(&clang_##n) n = nullptr;
  PREVIEW_API(FIELD)
#undef FIELD
#if CINDEX_VERSION_MINOR >= 64
  decltype(&clang_createIndexWithOptions) createIndexWithOptions = nullptr;
#endif
  bool available = false;
  ClangAPI() {
    auto lib = llvm::sys::DynamicLibrary::getPermanentLibrary(EDGLS_SYNTAX_LIBRARY);
    if (!lib.isValid())
      return;
#define LOAD(n)                                                                                                        \
  n = reinterpret_cast<decltype(n)>(lib.getAddressOfSymbol("clang_" #n));                                              \
  if (!n)                                                                                                              \
    return;
    PREVIEW_API(LOAD)
#undef LOAD
#if CINDEX_VERSION_MINOR >= 64
    createIndexWithOptions = reinterpret_cast<decltype(createIndexWithOptions)>(
        lib.getAddressOfSymbol("clang_createIndexWithOptions"));
#endif
    available = true;
  }
};
#undef PREVIEW_API

const ClangAPI &compiler() {
  static const ClangAPI api;
  return api;
}

int style(CXCursorKind k) {
  switch (k) {
  case CXCursor_StructDecl:
  case CXCursor_UnionDecl:
    return int(SymbolKind::Struct);
  case CXCursor_ClassDecl:
  case CXCursor_ClassTemplate:
    return int(SymbolKind::Class);
  case CXCursor_EnumDecl:
    return int(SymbolKind::Enum);
  case CXCursor_EnumConstantDecl:
    return int(SymbolKind::EnumMember);
  case CXCursor_Namespace:
  case CXCursor_NamespaceAlias:
    return int(SymbolKind::Namespace);
  case CXCursor_FunctionDecl:
  case CXCursor_FunctionTemplate:
    return int(SymbolKind::Function);
  case CXCursor_CXXMethod:
  case CXCursor_Destructor:
    return int(SymbolKind::Method);
  case CXCursor_Constructor:
    return int(SymbolKind::Constructor);
  case CXCursor_FieldDecl:
    return int(SymbolKind::Field);
  case CXCursor_VarDecl:
    return int(SymbolKind::Variable);
  case CXCursor_ParmDecl:
    return int(SymbolKind::Parameter) - int(SymbolKind::FirstExtension) + int(SymbolKind::FirstNonStandard);
  case CXCursor_TypeAliasDecl:
  case CXCursor_TypedefDecl:
    return int(SymbolKind::FirstNonStandard);
  case CXCursor_TemplateTypeParameter:
    return int(SymbolKind::TypeParameter);
  default:
    return 0;
  }
}

bool functionScope(CXCursorKind k) {
  return k == CXCursor_FunctionDecl || k == CXCursor_CXXMethod || k == CXCursor_Constructor ||
         k == CXCursor_Destructor || k == CXCursor_FunctionTemplate || k == CXCursor_LambdaExpr;
}
std::string clangString(const ClangAPI &api, CXString value) {
  const char *s = api.getCString(value);
  std::string result = s ? s : "";
  api.disposeString(value);
  return result;
}

// Use a precompiled header only with the real clang-cl command for this source.
// libclang checks its target, language flags and input files before loading it.
std::vector<const char *> projectArguments(const std::string &path, const std::vector<const char *> &command,
                                           std::string &mainFile, std::string &pchFile) {
  if (command.empty())
    return {};
  std::string driver = llvm::sys::path::filename(command.front()).lower();
  if (driver != "clang-cl.exe" && driver != "clang-cl")
    return {};
  std::vector<const char *> args{command.front()};
  bool header = lookupExtension(path).second;
  bool usePch = false;
  for (size_t i = 1; i < command.size(); ++i) {
    llvm::StringRef arg(command[i]);
    if (arg == "--" || arg == "-c" || arg == "/c" || arg.starts_with("/Fo") || arg.starts_with("/Fd"))
      continue;
    if (arg.starts_with("/Yu"))
      usePch = true;
    if (arg.starts_with("/Fp"))
      pchFile = arg.drop_front(3).str();
    std::string input = arg.str();
    std::replace(input.begin(), input.end(), '\\', '/');
    auto [lang, isHeader] = lookupExtension(input);
    if (lowerPathIfInsensitive(input) == lowerPathIfInsensitive(path) ||
        (header && llvm::sys::path::is_absolute(input) && lang != LanguageId::Unknown && !isHeader)) {
      if (!mainFile.empty())
        return {};
      mainFile = input;
      continue;
    }
    args.push_back(command[i]);
  }
  return !mainFile.empty() && usePch && !pchFile.empty() ? args : std::vector<const char *>{};
}

// CMake's forced wrapper ends directly after its single unconditional C++ include.
// A trailing sequence of macro directives can therefore run immediately after
// loading the native PCH, before the first token of the translation unit.
bool terminalHeader(llvm::StringRef wrapper, llvm::StringRef header) {
  bool included = false, conditional = false;
  while (!wrapper.empty()) {
    auto parts = wrapper.split('\n');
    auto line = parts.first.trim();
    wrapper = parts.second;
    if (line.empty() || line == "/* generated by CMake */" || line == "#pragma clang system_header")
      continue;
    if (!included && !conditional && line == "#ifdef __cplusplus") {
      conditional = true;
      continue;
    }
    if (included && conditional && (line == "#endif" || line == "#endif // __cplusplus")) {
      conditional = false;
      continue;
    }
    if (included || !line.consume_front("#include") || !(line = line.trim()).consume_front("\"") ||
        !line.consume_back("\"") || lowerPathIfInsensitive(line.str()) != lowerPathIfInsensitive(header.str()))
      return false;
    included = true;
  }
  return included && !conditional;
}

bool startsWithPragmaOnce(llvm::StringRef contents) {
  return contents.ltrim().split('\n').first.trim() == "#pragma once";
}

bool macroSuffix(llvm::StringRef base, llvm::StringRef live, std::string &tail) {
  if (base.empty() || !base.ends_with("\n") || base.rtrim().ends_with("\\") ||
      base.rtrim().ends_with("??/") || !live.consume_front(base) || live.empty())
    return false;
  llvm::StringRef remaining = live;
  while (!remaining.empty()) {
    auto parts = remaining.split('\n');
    remaining = parts.second;
    auto line = parts.first.trim();
    if (line.empty())
      continue;
    if (!line.consume_front("#"))
      return false;
    line = line.ltrim();
    if (!(line.consume_front("define") || line.consume_front("undef")) ||
        line.empty() || (line.front() != ' ' && line.front() != '\t'))
      return false;
    // Keep directive locations and include lookup independent of the virtual file.
    if (line.find_first_not_of(" \tABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != llvm::StringRef::npos)
      return false;
  }
  tail = live.str();
  return true;
}

struct PchInspector {
  const ClangAPI &api;
  CXIndex index;
  CXTranslationUnit tu = nullptr;
  llvm::sys::fs::file_status stamp;
  std::string path;
  explicit PchInspector(const ClangAPI &api) : api(api), index(api.createIndex(0, 0)) {}
  ~PchInspector() {
    if (tu) api.disposeTranslationUnit(tu);
    if (index) api.disposeIndex(index);
  }
};

// The inspector only answers membership questions. Each actual compiler parse
// still validates the PCH and its inputs. Workers share one read-only inspector.
bool prepareOverlay(const ClangAPI &api, const std::string &mainFile, const std::string &pchFile,
                    const std::vector<const char *> &args, std::vector<CXUnsavedFile> &buffers,
                    std::string &replayed, std::string &tail) {
  std::string wrapper, through;
  bool plainCpp = lookupExtension(mainFile).first == LanguageId::Cpp;
  for (llvm::StringRef arg : args) {
    if (arg == "-x" || arg == "-TC" || arg == "/TC" || arg.starts_with("/Tc") ||
        arg.contains("__cplusplus") || arg.starts_with("-include") || arg.starts_with("-imacros"))
      plainCpp = false;
    if (arg.consume_front("/FI")) {
      if (!wrapper.empty()) return false;
      wrapper = arg.str();
    } else if (arg.consume_front("/Yu"))
      through = arg.str();
  }
  if (plainCpp && buffers.size() == 1 && !wrapper.empty() && wrapper == through) {
    auto &buffer = buffers.front();
    auto wrapperText = sharedFileContent(wrapper);
    auto base = sharedFileContent(buffer.Filename);
    if (wrapperText && base && terminalHeader(*wrapperText, buffer.Filename) &&
        startsWithPragmaOnce(*base) &&
        macroSuffix(*base, {buffer.Contents, buffer.Length}, tail)) {
      replayed = buffer.Filename;
      buffers.clear();
      return true;
    }
  }
  static std::mutex inspectorMutex;
  std::lock_guard lock(inspectorMutex);
  static PchInspector inspector(api);
  if (!inspector.index) return false;
  llvm::sys::fs::file_status status;
  if (llvm::sys::fs::status(pchFile, status))
    return false;
  if (!inspector.tu || inspector.path != pchFile || inspector.stamp.getUniqueID() != status.getUniqueID() ||
      inspector.stamp.getSize() != status.getSize() || inspector.stamp.getLastModificationTime() != status.getLastModificationTime()) {
    if (inspector.tu)
      api.disposeTranslationUnit(inspector.tu);
    inspector.tu = nullptr;
    if (api.createTranslationUnit2(inspector.index, pchFile.c_str(), &inspector.tu) != CXError_Success)
      return false;
    inspector.stamp = status;
    inspector.path = pchFile;
  }
  for (auto it = buffers.begin(); it != buffers.end();) {
    auto file = api.getFile(inspector.tu, it->Filename);
    size_t size = 0;
    auto compiled = file ? api.getFileContents(inspector.tu, file, &size) : nullptr;
    if (!compiled) {
      ++it;
      continue;
    }
    if (!plainCpp || !replayed.empty() || wrapper.empty() || wrapper != through)
      return false;
    auto wrapperFile = api.getFile(inspector.tu, wrapper.c_str());
    size_t wrapperSize = 0;
    auto text = wrapperFile ? api.getFileContents(inspector.tu, wrapperFile, &wrapperSize) : nullptr;
    if (!text || !terminalHeader({text, wrapperSize}, it->Filename) ||
        !startsWithPragmaOnce({compiled, size}) ||
        !macroSuffix({compiled, size}, {it->Contents, it->Length}, tail))
      return false;
    replayed = it->Filename;
    it = buffers.erase(it);
  }
  return true;
}

bool hasErrors(const ClangAPI &api, CXTranslationUnit tu, bool &fatal) {
  for (unsigned i = 0; i < api.getNumDiagnostics(tu); ++i) {
    auto diagnostic = api.getDiagnostic(tu, i);
    auto severity = api.getDiagnosticSeverity(diagnostic);
    fatal = severity == CXDiagnostic_Fatal;
    bool error = severity >= CXDiagnostic_Error;
    api.disposeDiagnostic(diagnostic);
    if (error)
      return true;
  }
  return false;
}

std::optional<Location> cursorLocation(const ClangAPI &api, CXTranslationUnit tu, CXCursor cursor) {
  CXFile file;
  unsigned line, column, offset;
  api.getFileLocation(api.getCursorLocation(cursor), &file, &line, &column, &offset);
  if (!file || !line || !column || column - 1 > offset)
    return {};
  size_t size = 0;
  const char *contents = api.getFileContents(tu, file, &size);
  std::string name = clangString(api, api.getCursorSpelling(cursor));
  if (!contents || name.empty() || offset > size || size - offset < name.size() ||
      std::memcmp(contents + offset, name.data(), name.size()) != 0)
    return {};
  auto utf16 = [](const char *b, const char *e) {
    int width = 0;
    for (; b != e; ++b) {
      auto c = static_cast<unsigned char>(*b);
      if ((c & 0xc0) != 0x80)
        width += c >= 0xf0 ? 2 : 1;
    }
    return width;
  };
  Position start{int(line - 1), utf16(contents + offset - (column - 1), contents + offset)};
  Position end{start.line, start.character + utf16(name.data(), name.data() + name.size())};
  std::string path = clangString(api, api.getFileName(file));
  std::replace(path.begin(), path.end(), '\\', '/');
  return Location{DocumentUri::fromPath(path), {start, end}};
}

PreviewDeclaration projectDeclaration(const ClangAPI &api, CXTranslationUnit tu, CXCursor decl) {
  PreviewDeclaration result;
  auto type = api.getCursorType(decl);
  if (type.kind == CXType_Invalid || api.isInvalidDeclaration(decl))
    return result;
  auto name = clangString(api, api.getCursorSpelling(decl));
  auto spelling = clangString(api, api.getTypeSpelling(type));
  if (!spelling.empty())
    result.spelling = name + " : " + spelling;
  auto definition = api.getCursorDefinition(decl);
  if (auto location = cursorLocation(api, tu, definition)) {
    result.range = location->range;
    result.definitionUri = location->uri.raw_uri;
  }
  auto canonical = api.getCanonicalType(type);
  if (canonical.kind == CXType_Pointer || canonical.kind == CXType_LValueReference ||
      canonical.kind == CXType_RValueReference)
    canonical = api.getPointeeType(canonical);
  auto target = api.getTypeDeclaration(canonical);
  if (style(target.kind))
    result.typeDefinition = cursorLocation(api, tu, api.getCursorDefinition(target));
  return result;
}
} // namespace
#endif

bool hasMemberCompiler() {
#ifdef EDGLS_SYNTAX_LIBRARY
  return compiler().available;
#else
  return false;
#endif
}

std::vector<CompletionItem> completeMembers(const std::string &path, const std::string &commandSource, bool inferred,
    const std::vector<const char *> &command, const std::string &directory, std::string source,
    std::optional<Position> position, uint64_t generation, const std::vector<std::pair<std::string, std::string>> &overlays,
    bool detailed, bool snippets) {
#ifdef EDGLS_SYNTAX_LIBRARY
  const auto &api = compiler();
  if (!api.available || command.empty() || source.size() > UINT_MAX)
    return {};
  // Complete at the start of the identifier. The compiler supplies the full
  // overload set; the client may change the typed prefix or erase it.
  size_t offset = position ? getOffsetForPosition(*position, source) : 0;
  if (position) {
    size_t end = offset;
    while (end < source.size() && isAsciiIdentifierContinue(source[end]))
      ++end;
    source.erase(offset, end - offset);
  }
  struct Session {
    CXIndex index = nullptr;
    CXTranslationUnit tu = nullptr;
    std::string path, main, source;
    std::vector<std::string> flags;
    std::vector<std::pair<std::string, std::string>> overlays;
    uint64_t generation = 0;
    size_t offset = SIZE_MAX;
    bool detailed = false, snippets = false;
    std::vector<CompletionItem> items;
    ~Session() {
      if (tu) compiler().disposeTranslationUnit(tu);
      if (index) compiler().disposeIndex(index);
    }
  };
  static thread_local Session session;
  // For a known include, keep the translation unit that supplies its macros.
  // An inferred command can borrow unrelated flags but must parse the open file.
  bool header = lookupExtension(path).second;
  const std::string &main = header && !inferred ? commandSource : path;
  std::vector<std::string> flags{command[0]};
  auto driver = llvm::sys::path::filename(command[0]).lower();
  bool msvc = driver == "cl.exe" || driver == "cl";
  if (msvc)
    flags.emplace_back("--driver-mode=cl");
  if (!directory.empty())
    flags.emplace_back("-working-directory=" + directory);
  auto normalized = [](std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    return lowerPathIfInsensitive(value);
  };
  const auto input = normalized(commandSource);
  for (size_t i = 1; i < command.size(); ++i) {
    llvm::StringRef arg(command[i]);
    if ((arg == "-o" || arg == "-MF" || arg == "-MT" || arg == "-MQ") && i + 1 < command.size()) {
      ++i;
      continue;
    }
    if (arg == "--" || arg == "-c" || arg == "/c" || arg.starts_with("/Fo") || arg.starts_with("/Fd") ||
        normalized(arg.str()) == input)
      continue;
    if (!llvm::sys::path::is_absolute(arg) && !arg.starts_with("-") && !arg.starts_with("/") &&
        normalized(directory + "/" + arg.str()) == input)
      continue;
    flags.emplace_back(arg);
  }
  if (header && inferred && lookupExtension(commandSource).first == LanguageId::Cpp) {
    if (driver == "clang-cl" || driver == "clang-cl.exe" || msvc)
      flags.emplace_back("/TP");
    else {
      flags.emplace_back("-x");
      flags.emplace_back("c++-header");
    }
  }
  std::vector<CXUnsavedFile> buffers{{path.c_str(), source.data(), static_cast<unsigned long>(source.size())}};
  for (const auto &[name, value] : overlays)
    buffers.push_back({name.c_str(), value.data(), static_cast<unsigned long>(value.size())});
  if (!session.tu || session.path != path || session.main != main || session.generation != generation ||
      session.flags != flags || session.overlays != overlays) {
    if (session.tu) api.disposeTranslationUnit(session.tu);
    session.tu = nullptr;
    session.offset = SIZE_MAX;
#if CINDEX_VERSION_MINOR >= 64
    if (!session.index && api.createIndexWithOptions) {
      CXIndexOptions options{};
      options.Size = sizeof(options);
      options.StorePreamblesInMemory = 1;
      session.index = api.createIndexWithOptions(&options);
    }
#endif
    if (!session.index) session.index = api.createIndex(0, 0);
    if (!session.index) return {};
    auto parse = [&](bool usePch) {
      std::vector<const char *> args;
      std::vector<std::string> forcedHeaders;
      for (size_t i = 0; i < flags.size(); ++i) {
        llvm::StringRef arg(flags[i]);
        // Keep the forced textual header when the PCH was produced by MSVC,
        // is out of date, or would conceal an unsaved include.
        if (!usePch && (arg.starts_with("/Yu") || arg.starts_with("/Fp") ||
                        arg.starts_with("-Yu") || arg.starts_with("-Fp")))
          continue;
        if (!usePch && arg == "-include-pch" && i + 1 < flags.size()) {
          if (!args.empty() && llvm::StringRef(args.back()) == "-Xclang")
            args.pop_back();
          if (flags[i + 1] == "-Xclang" && i + 2 < flags.size()) ++i;
          const auto &pch = flags[++i];
          llvm::SmallString<256> file(pch);
          if (!llvm::sys::path::is_absolute(file)) {
            file = directory;
            llvm::sys::path::append(file, pch);
          }
          CXTranslationUnit saved = nullptr;
          if (api.createTranslationUnit2(session.index, file.c_str(), &saved) != CXError_Success || !saved)
            return CXError_ASTReadError;
          auto headerName = clangString(api, api.getTranslationUnitSpelling(saved));
          api.disposeTranslationUnit(saved);
          if (headerName.empty()) return CXError_ASTReadError;
          forcedHeaders.push_back(std::move(headerName));
          continue;
        }
        args.push_back(arg.data());
      }
      for (const auto &headerName : forcedHeaders) {
        args.push_back("-include");
        args.push_back(headerName.c_str());
      }
      unsigned opts = CXTranslationUnit_PrecompiledPreamble | CXTranslationUnit_CreatePreambleOnFirstParse |
                      CXTranslationUnit_SkipFunctionBodies | CXTranslationUnit_KeepGoing;
      return api.parseTranslationUnit2FullArgv(session.index, main.c_str(), args.data(), int(args.size()),
                                               buffers.data(), unsigned(buffers.size()), opts, &session.tu);
    };
    bool usePch = !msvc && !header && overlays.empty();
    auto error = parse(usePch);
    if (error == CXError_ASTReadError && usePch) {
      if (session.tu) api.disposeTranslationUnit(session.tu);
      session.tu = nullptr;
      error = parse(false);
    }
    if (error != CXError_Success) {
      if (session.tu) api.disposeTranslationUnit(session.tu);
      session.tu = nullptr;
      return {};
    }
    session.path = path;
    session.main = main;
    session.flags = std::move(flags);
    session.overlays = overlays;
    session.generation = generation;
  }
  if (!position) return {};
  if (session.offset == offset && session.source == source && session.detailed == detailed && session.snippets == snippets)
    return session.items;
  // libclang takes a one-based byte column. LSP columns use UTF-16.
  size_t lineStart = offset ? source.rfind('\n', offset - 1) : std::string::npos;
  unsigned col = unsigned(offset - (lineStart == std::string::npos ? 0 : lineStart + 1)) + 1;
  std::unique_ptr<CXCodeCompleteResults, decltype(api.disposeCodeCompleteResults)> matches(
      api.codeCompleteAt(session.tu, path.c_str(), unsigned(position->line + 1), col,
                         buffers.data(), unsigned(buffers.size()), 0), api.disposeCodeCompleteResults);
  if (!matches)
    return {};
  const auto contexts = api.codeCompleteGetContexts(matches.get());
  if (!(contexts & (CXCompletionContext_DotMemberAccess | CXCompletionContext_ArrowMemberAccess)) ||
      contexts == CXCompletionContext_Unknown)
    return std::vector<CompletionItem>{};
  std::vector<CompletionItem> items;
  for (unsigned i = 0; i < matches->NumResults; ++i) {
    auto &match = matches->Results[i];
    auto cs = match.CompletionString;
    if (api.getCompletionAvailability(cs) >= CXAvailability_NotAvailable ||
        match.CursorKind == CXCursor_Destructor || match.CursorKind == CXCursor_Constructor)
      continue;
    CompletionItem item{};
    bool callable = match.CursorKind == CXCursor_CXXMethod || match.CursorKind == CXCursor_FunctionTemplate ||
                    match.CursorKind == CXCursor_FunctionDecl;
    item.kind = callable ? CompletionItemKind::Method :
                match.CursorKind == CXCursor_FieldDecl ? CompletionItemKind::Field :
                match.CursorKind == CXCursor_EnumConstantDecl ? CompletionItemKind::EnumMember :
                match.CursorKind == CXCursor_VarDecl ? CompletionItemKind::Variable : CompletionItemKind::Class;
    std::string signature, resultType;
    for (unsigned j = 0, n = api.getNumCompletionChunks(cs); j < n; ++j) {
      auto kind = api.getCompletionChunkKind(cs, j);
      if (kind == CXCompletionChunk_Informative || kind == CXCompletionChunk_Optional)
        continue;
      auto chunk = clangString(api, api.getCompletionChunkText(cs, j));
      if (kind == CXCompletionChunk_ResultType) {
        resultType = std::move(chunk);
      } else {
        if (kind == CXCompletionChunk_TypedText) item.filterText = chunk;
        signature += chunk;
      }
    }
    llvm::StringRef name(item.filterText);
    if (name.empty() || (name.consume_front("operator") && !name.empty() && !isAsciiIdentifierContinue(name.front())) ||
        llvm::StringRef(signature).ends_with("::"))
      continue;
    item.detail = resultType.empty() ? signature : resultType + " " + signature;
    item.label = detailed ? signature : item.filterText;
    item.textEdit.newText = item.filterText;
    if (callable && snippets) {
      item.textEdit.newText += "($1)$0";
      item.insertTextFormat = InsertTextFormat::Snippet;
    }
    item.priority_ = api.getCompletionPriority(cs);
    items.push_back(std::move(item));
  }
  session.offset = offset;
  session.source = std::move(source);
  session.items = std::move(items);
  session.detailed = detailed;
  session.snippets = snippets;
  return session.items;
#else
  return {};
#endif
}


void primeSyntaxPreview() {
#ifdef EDGLS_SYNTAX_LIBRARY
  (void)compiler();
#endif
}

std::shared_ptr<SyntaxPreview> buildSyntaxPreview(const std::string &path, uint64_t revision, const std::string &source,
                                                  const std::vector<const char *> &command, uint64_t projectRevision,
                                                  const std::vector<std::pair<std::string, std::string>> &dirtyFiles,
                                                  bool fresh, bool &needsFresh, bool scalarOnly, const HoverQueries *queries) {
#ifdef EDGLS_SYNTAX_LIBRARY
  const auto &api = compiler();
  if (!api.available || source.size() > UINT_MAX)
    return {};
  std::vector<std::string> flags{"-x",
                                 llvm::StringRef(path).ends_with(".c") ? "c" : "c++",
                                 "-ferror-limit=0",
                                 "-fms-extensions",
                                 "-nostdinc",
                                 "-nostdinc++"};
  if (flags[1] == "c++")
    flags.push_back("-std=c++23");
  for (size_t i = 1; i < command.size(); ++i) {
    llvm::StringRef arg(command[i]);
    if (arg.starts_with("--target=") || arg.starts_with("-std="))
      flags.push_back(arg.str());
    else if (arg.starts_with("-D") || arg.starts_with("/D") || arg.starts_with("-U") || arg.starts_with("/U")) {
      std::string flag = arg.str();
      flag[0] = '-';
      if (flag.size() == 2 && i + 1 < command.size())
        flag += command[++i];
      flags.push_back(std::move(flag));
    }
  }
  std::vector<const char *> args;
  for (auto &flag : flags)
    args.push_back(flag.c_str());
  std::string mainFile, pchFile;
  if (projectRevision) {
    args = projectArguments(path, command, mainFile, pchFile);
    if (args.empty())
      return {};
    if (!fresh && !lastWriteTime(pchFile)) {
      needsFresh = true;
      return {};
    }
  }
  std::unique_ptr<void, decltype(api.disposeIndex)> index(api.createIndex(0, 0), api.disposeIndex);
  if (!index)
    return {};
  bool importedHeader = projectRevision && lowerPathIfInsensitive(mainFile) != lowerPathIfInsensitive(path);
  if (importedHeader && scalarOnly)
    return {};
  std::vector<CXUnsavedFile> buffers;
  for (const auto &[name, contents] : dirtyFiles) {
    if (contents.size() > UINT_MAX)
      return {};
    buffers.push_back({name.c_str(), contents.data(), static_cast<unsigned long>(contents.size())});
  }
  CXUnsavedFile open{path.c_str(), source.data(), static_cast<unsigned long>(source.size())};
  if (importedHeader) {
    auto disk = sharedFileContent(path);
    if (!disk)
      return {};
    if (*disk != source)
      buffers.push_back(open);
  }
  std::string replayed, tail, patchFile, patchArg;
  auto originalBuffers = buffers;
  if (fresh) {
    // Preserve forced includes and every target option. Only the binary PCH
    // switches must be removed so clang reads the live input text instead.
    args.erase(std::remove_if(args.begin(), args.end(),
                              [](llvm::StringRef arg) { return arg.starts_with("/Yu") || arg.starts_with("/Fp"); }),
               args.end());
  } else if (!buffers.empty() && !prepareOverlay(api, mainFile, pchFile, args, buffers, replayed, tail)) {
    if (!scalarOnly) {
      needsFresh = true;
      return {};
    }
    buffers = std::move(originalBuffers);
    replayed.clear();
    tail.clear();
    args.erase(std::remove_if(args.begin(), args.end(),
                              [](llvm::StringRef arg) { return arg.starts_with("/Yu") || arg.starts_with("/Fp"); }),
               args.end());
  }
  if (!replayed.empty()) {
    LOG_V(1) << "reuse precompiled prefix for " << path << " via " << replayed;
    if (importedHeader && lowerPathIfInsensitive(replayed) == lowerPathIfInsensitive(path)) {
      needsFresh = true;
      return {};
    }
    // Give the compiler an anonymous absolute forced input outside the
    // project's normal include search paths. It lives entirely in the overlay.
    llvm::SmallString<256> unique;
    if (llvm::sys::fs::getPotentiallyUniqueTempFileName("edgls-pch", "h", unique)) {
      needsFresh = true;
      return {};
    }
    patchFile = llvm::sys::path::convert_to_slash(unique);
    patchArg = "/FI" + patchFile;
    args.push_back(patchArg.c_str());
    buffers.push_back({patchFile.c_str(), tail.data(), static_cast<unsigned long>(tail.size())});
  }
  if (!importedHeader)
    buffers.push_back(open);

  if (scalarOnly) {
#ifdef EDGLS_HOVER_PREPROCESSOR
    if (importedHeader || !projectRevision)
      return {};
    std::vector<std::pair<std::string, std::string_view>> views;
    for (auto &buffer : buffers)
      views.emplace_back(buffer.Filename, std::string_view(buffer.Contents, buffer.Length));
    auto result = std::make_shared<SyntaxPreview>();
    result->path = path;
    result->revision = revision;
    result->projectRevision = projectRevision;
    result->scalars = preprocessScalarHovers(path, args, views);
    for (auto &proof : result->scalars.macros)
      if (!replayed.empty() && lowerPathIfInsensitive(proof.file) == lowerPathIfInsensitive(patchFile))
        for (auto &[name, live] : dirtyFiles)
          if (name == replayed) {
            proof.file = replayed;
            proof.offset += static_cast<unsigned>(live.size() - tail.size());
            break;
          }
    LOG_V(1) << "preprocessed scalar hovers for " << path << ": " << result->scalars.types.size();
    return result;
#else
    return {};
#endif
  }
  auto parse = projectRevision ? api.parseTranslationUnit2FullArgv : api.parseTranslationUnit2;
  unsigned options = projectRevision ? 0 : CXTranslationUnit_SingleFileParse | CXTranslationUnit_KeepGoing;
  if (!projectRevision && lookupExtension(path).second)
    options |= CXTranslationUnit_DetailedPreprocessingRecord;
  CXTranslationUnit tu = nullptr;
  auto err = parse(index.get(), projectRevision ? mainFile.c_str() : path.c_str(), args.data(), int(args.size()),
                   buffers.data(), unsigned(buffers.size()), options, &tu);
  std::unique_ptr<CXTranslationUnitImpl, decltype(api.disposeTranslationUnit)> unit(tu, api.disposeTranslationUnit);
  bool fatal = false;
  if (err != CXError_Success || !tu || (projectRevision && hasErrors(api, tu, fatal))) {
    // libclang reports an incompatible or stale compiled input as an AST read
    // error. The same command can still be valid with its forced header text.
    needsFresh = projectRevision && !fresh && (err == CXError_ASTReadError || fatal || !replayed.empty());
    return {};
  }

  for (const auto &[name, contents] : dirtyFiles) {
    auto input = api.getFile(tu, name.c_str());
    size_t size = 0;
    auto loaded = input ? api.getFileContents(tu, input, &size) : nullptr;
    if (name == replayed) {
      if (!loaded || size != contents.size() - tail.size() ||
          std::memcmp(loaded, contents.data(), size) != 0) {
        needsFresh = true;
        return {};
      }
      continue;
    }
    if (loaded && contents != std::string_view(loaded, size))
      return {};
  }
  if (!replayed.empty()) {
    auto patch = api.getFile(tu, patchFile.c_str());
    size_t size = 0;
    auto bytes = patch ? api.getFileContents(tu, patch, &size) : nullptr;
    if (!bytes || llvm::StringRef(bytes, size) != tail) {
      needsFresh = true;
      return {};
    }
  }
  auto file = api.getFile(tu, path.c_str());
  // An inferred owner might not include this header. Also verify the actual
  // imported bytes, since a PCH cannot incorporate an unsaved header edit.
  size_t importedSize = 0;
  auto imported = importedHeader && file ? api.getFileContents(tu, file, &importedSize) : nullptr;
  if (!file || (importedHeader && (!imported || source != std::string_view(imported, importedSize))))
    return {};
  auto offset = [&](CXSourceLocation loc) {
    CXFile f;
    unsigned byte;
    api.getFileLocation(loc, &f, nullptr, nullptr, &byte);
    return f == file && byte <= source.size() ? byte : UINT_MAX;
  };
  // Serve queued cursor queries straight from the checked project AST before
  // annotating every token and loading definition locations for the whole file.
  if (queries && projectRevision) {
    auto answers = std::make_shared<SyntaxPreview>();
    answers->path = path;
    answers->revision = revision;
    answers->projectRevision = projectRevision;
    for (auto position : queries->take()) {
      unsigned point = getOffsetForPosition(position, source);
      if (point >= source.size() || !isAsciiIdentifierContinue(source[point])) continue;
      unsigned begin = point, end = point + 1;
      while (begin && isAsciiIdentifierContinue(source[begin-1])) --begin;
      while (end < source.size() && isAsciiIdentifierContinue(source[end])) ++end;
      auto cursor = api.getCursor(tu, api.getLocationForOffset(tu, file, point));
      auto decl = api.getCursorReferenced(cursor);
      if (!style(decl.kind)) decl = cursor;
      auto name = clangString(api, api.getCursorSpelling(decl));
      if (!style(decl.kind) || api.isInvalidDeclaration(decl) || name != source.substr(begin, end - begin)) continue;
      auto type = api.getCursorType(decl);
      auto spelling = clangString(api, api.getTypeSpelling(type));
      if (type.kind == CXType_Invalid || spelling.empty()) continue;
      lsRange range{{position.line, position.character - int(point - begin)},
                    {position.line, position.character + int(end - point)}};
      answers->tokens.push_back({range, style(decl.kind), int(answers->declarations.size())});
      answers->declarations.push_back({range, name + " : " + spelling});
    }
    if (!answers->tokens.empty()) {
      std::sort(answers->tokens.begin(), answers->tokens.end(), [](auto &a, auto &b){return a.range.start < b.range.start;});
      queries->publish(std::move(answers));
    }
  }
  CXToken *raw = nullptr;
  unsigned count = 0;
  api.tokenize(
      tu,
      api.getRange(api.getLocationForOffset(tu, file, 0), api.getLocationForOffset(tu, file, unsigned(source.size()))),
      &raw, &count);
  std::vector<CXCursor> cursors(count);
  if (count)
    api.annotateTokens(tu, raw, count, cursors.data());

  auto result = std::make_shared<SyntaxPreview>();
  result->path = path;
  result->revision = revision;
  result->projectRevision = projectRevision;
  std::unordered_map<CXFile, std::unordered_map<unsigned, int>> projectDeclarations;
  std::unordered_map<unsigned, int> local_declarations;
  unsigned byte = 0;
  Position pos{};
  auto advance = [&](unsigned end) {
    while (byte < end) {
      unsigned char c = source[byte++];
      if (c == '\n') {
        ++pos.line;
        pos.character = 0;
      } else if ((c & 0xc0) != 0x80)
        pos.character += c >= 0xf0 ? 2 : 1;
    }
    return pos;
  };
  for (unsigned i = 0; i < count; ++i) {
    auto extent = api.getTokenExtent(tu, raw[i]);
    unsigned begin = offset(api.getRangeStart(extent)), end = offset(api.getRangeEnd(extent));
    if (begin < byte || end > source.size() || begin >= end)
      continue;
    lsRange span{advance(begin), advance(end)};
    if (span.start.line != span.end.line)
      continue; // Leave multiline literals and comments to the editor grammar.
    auto kind = api.getTokenKind(raw[i]);
    llvm::StringRef word(source.data() + begin, end - begin);
    if (!projectRevision && kind == CXToken_Comment && word.starts_with("//") &&
        !word.starts_with("///") && !word.starts_with("//!") && !word.contains('\\') && !word.contains('?'))
      result->lineComments.emplace_back(begin, end);
    int token = 0, target = -1;
    if (kind == CXToken_Keyword)
      token = word == "true" || word == "false" ? int(SymbolKind::Boolean) : previewKeyword;
    else if (kind == CXToken_Literal)
      token = word.contains('"') || (word.contains('\'') && !std::isdigit(static_cast<unsigned char>(word.front())))
                  ? int(SymbolKind::String)
                  : int(SymbolKind::Number);
    else if (!projectRevision && kind == CXToken_Identifier && cursors[i].kind == CXCursor_MacroDefinition &&
             offset(api.getCursorLocation(cursors[i])) == begin) {
      // The spelling at a definition is present in the open buffer even while
      // its users are being recompiled. Keep expansions on the project path.
      unsigned finish = offset(api.getRangeEnd(api.getCursorExtent(cursors[i])));
      if (finish >= end && finish <= source.size()) {
        token = previewMacro;
        target = int(result->declarations.size());
        result->declarations.push_back({span, "#define " + source.substr(begin, finish - begin), {}, {}, begin});
      }
    } else if (kind == CXToken_Identifier) {
      CXCursor decl = api.getCursorReferenced(cursors[i]);
      if (!style(decl.kind))
        decl = cursors[i];
      token = style(decl.kind);
      if (!token)
        continue;
      CXString name = api.getCursorSpelling(decl);
      const char *spelling = api.getCString(name);
      const bool named = spelling && word == spelling;
      api.disposeString(name);
      if (!named)
        continue; // Recovery cursors can span unrelated identifiers.
      unsigned site = offset(api.getCursorLocation(decl));
      if (projectRevision) {
        CXFile origin;
        unsigned point;
        api.getFileLocation(api.getCursorLocation(decl), &origin, nullptr, nullptr, &point);
        if (origin && !api.isInvalidDeclaration(decl)) {
          auto [it, inserted] = projectDeclarations[origin].try_emplace(point, int(result->declarations.size()));
          if (inserted)
            result->declarations.push_back(projectDeclaration(api, tu, decl));
          target = it->second;
        }
      } else if (((decl.kind == CXCursor_ParmDecl || decl.kind == CXCursor_VarDecl) &&
                  functionScope(api.getCursorSemanticParent(decl).kind)) ||
                 ((decl.kind == CXCursor_StructDecl || decl.kind == CXCursor_ClassDecl ||
                   decl.kind == CXCursor_EnumDecl) &&
                  site != UINT_MAX && site == offset(api.getCursorLocation(api.getCursorDefinition(decl))))) {
        if (site == begin) {
          unsigned start = offset(api.getRangeStart(api.getCursorExtent(decl)));
          if (start <= begin && end - start <= 192) {
            std::string declaration = source.substr(start, end - start);
            if (declaration.find_first_of("\r\n;{}#") == std::string::npos) {
              target = int(result->declarations.size());
              local_declarations[site] = target;
              result->declarations.push_back({span, std::move(declaration), {}, {}, begin});
            }
          }
        } else if (auto it = local_declarations.find(site); it != local_declarations.end())
          target = it->second;
      }
    }
    if (token)
      result->tokens.push_back({span, token, target, begin, end - begin});
  }
  api.disposeTokens(tu, raw, count);
  return result;
#else
  return {};
#endif
}
} // namespace ccls
