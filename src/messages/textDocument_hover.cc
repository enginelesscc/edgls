// Copyright 2017-2018 ccls Authors
// SPDX-License-Identifier: Apache-2.0

#include "message_handler.hh"
#include "pipeline.hh"
#include "query.hh"

namespace ccls {
namespace {
struct MarkedString {
  std::optional<std::string> language;
  std::string value;
};
struct Hover {
  std::vector<MarkedString> contents;
  std::optional<lsRange> range;
};

void reflect(JsonWriter &vis, MarkedString &v) {
  // If there is a language, emit a `{language:string, value:string}` object. If
  // not, emit a string.
  if (v.language) {
    vis.startObject();
    REFLECT_MEMBER(language);
    REFLECT_MEMBER(value);
    vis.endObject();
  } else {
    reflect(vis, v.value);
  }
}
REFLECT_STRUCT(Hover, contents, range);

const char *languageIdentifier(LanguageId lang) {
  switch (lang) {
    // clang-format off
  case LanguageId::C: return "c";
  case LanguageId::Cpp: return "cpp";
  case LanguageId::ObjC: return "objective-c";
  case LanguageId::ObjCpp: return "objective-cpp";
  default: return "";
    // clang-format on
  }
}

// Returns the hover or detailed name for `sym`, if any.
std::pair<std::optional<MarkedString>, std::optional<MarkedString>> getHover(DB *db, LanguageId lang, SymbolRef sym,
                                                                             int file_id) {
  const char *comments = nullptr;
  std::optional<MarkedString> ls_comments, hover;
  withEntity(db, sym, [&](const auto &entity) {
    for (auto &d : entity.def) {
      if (!comments && d.comments[0])
        comments = d.comments;
      if (d.spell) {
        if (d.comments[0])
          comments = d.comments;
        if (const char *s = d.hover[0] ? d.hover : d.detailed_name[0] ? d.detailed_name : nullptr) {
          if (!hover)
            hover = {languageIdentifier(lang), s};
          else if (strlen(s) > hover->value.size())
            hover->value = s;
        }
        if (d.spell->file_id == file_id)
          break;
      }
    }
    if (!hover && entity.def.size()) {
      auto &d = entity.def[0];
      hover = {languageIdentifier(lang)};
      if (d.hover[0])
        hover->value = d.hover;
      else if (d.detailed_name[0])
        hover->value = d.detailed_name;
    }
    if (comments)
      ls_comments = MarkedString{std::nullopt, comments};
  });
  return {hover, ls_comments};
}
} // namespace

void MessageHandler::textDocument_hover(TextDocumentPositionParam &param, ReplyOnce &reply) {
  if (g_config->index.staged) {
    auto *wf = wfiles->getFile(param.textDocument.uri.getPath());
    if (wf && (wf->headerInputsChanged || !wf->hasIndexedLine(param.position.line))) {
      auto respond = [&](const PreviewToken &token, const std::string &spelling) {
        Hover result;
        result.range = token.range;
        result.contents.push_back({std::string("cpp"), spelling});
        reply(result);
      };
      if (wf->localPreview && wf->localPreview->revision == wf->revision)
        if (auto *token = wf->localPreview->at(param.position); token && token->kind == previewMacro && token->declaration >= 0)
          return respond(*token, wf->localPreview->declarations[token->declaration].spelling);
      if (wf->preview && wf->preview->projectRevision == wfiles->projectRevision) {
        auto *token = wf->preview->at(param.position);
        if (token && token->declaration >= 0) {
          const auto &decl = wf->preview->declarations[token->declaration];
          if (!decl.spelling.empty()) return respond(*token, decl.spelling);
        }
      }
      if (wf->cursorHovers && wf->cursorHovers->revision == wf->revision &&
          wf->cursorHovers->projectRevision == wfiles->projectRevision) {
        if (auto *token = wf->cursorHovers->at(param.position))
          return respond(*token, wf->cursorHovers->declarations[token->declaration].spelling);
      }
      if (wf->localPreview && wf->scalarPreview) {
        auto *token = wf->localPreview->at(param.position);
        if (token && token->declaration >= 0) {
          const auto &facts = wf->scalarPreview->scalars;
          auto binding = facts.bindings.find(token->offset);
          if (binding != facts.bindings.end() && wf->localPreview->declarations[token->declaration].offset == binding->second) {
            auto type = facts.types.find(binding->second);
            if (type != facts.types.end())
              return respond(*token, wf->buffer_content.substr(token->offset, token->bytes) + " : " + type->second);
          }
        }
      }
      pipeline::requestHover(wf->filename, wf->revision, wfiles->projectRevision, param.position);
      if (wf->scalarAttempt != wfiles->projectRevision) {
        wf->scalarAttempt = wfiles->projectRevision;
        pipeline::scheduleScalarHover(wf->filename);
        if (!wf->localPreview) pipeline::schedulePreview(wf->filename);
      }
      if (wf->headerInputsChanged) {
        if (auto *decl = fallbackDeclaration(*wf, param.position); decl && !decl->spelling.empty())
          return respond(*wf->preview->at(param.position), decl->spelling);
        if (!overdue) {
          if (g_config->index.onChange && !wf->typesPending && wf->headerIndexAttempt != wfiles->projectRevision) {
            wf->headerIndexAttempt = wfiles->projectRevision;
            pipeline::index(wf->filename, {}, IndexMode::OnChange, false);
          }
          throw NotIndexed{wf->filename};
        }
        return reply(JsonNull{});
      }
    }
  }
  if (auto *open = previewForPosition(param)) {
    const auto *token = open->preview->at(param.position);
    const auto &spelling = open->preview->declarations[token->declaration].spelling;
    // A source-only declaration cannot tell the user what auto deduced.
    // Keep that hover pending for the project type or the EDG result.
    bool inferred = !open->preview->projectRevision &&
                    (spelling.find("auto") != std::string::npos || spelling.find("decltype") != std::string::npos);
    if (!spelling.empty() && !inferred) {
      Hover result;
      result.range = token->range;
      result.contents.push_back({std::string("cpp"), spelling});
      return reply(result);
    }
    if (!overdue)
      throw NotIndexed{open->filename};
  }
  auto [file, wf] = findOrFail(param.textDocument.uri.getPath(), reply);
  if (!wf)
    return;

  Hover result;
  for (SymbolRef sym : findSymbolsAtLocation(wf, file, param.position)) {
    std::optional<lsRange> ls_range = getLsRange(wfiles->getFile(file->def->path), sym.range);
    if (!ls_range)
      continue;

    auto [hover, comments] = getHover(db, file->def->language, sym, file->id);
    if (comments || hover) {
      result.range = *ls_range;
      if (comments)
        result.contents.push_back(*comments);
      if (hover)
        result.contents.push_back(*hover);
      break;
    }
  }

  if (result.contents.empty())
    if (auto *decl = fallbackDeclaration(*wf, param.position); decl && !decl->spelling.empty())
      result.contents.push_back({std::string("cpp"), decl->spelling});
  reply(result);
}
} // namespace ccls
