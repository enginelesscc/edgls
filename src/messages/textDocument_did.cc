// Copyright 2017-2018 ccls Authors
// SPDX-License-Identifier: Apache-2.0

#include "message_handler.hh"
#include "log.hh"
#include "pipeline.hh"
#include "project.hh"
#include "sema_manager.hh"
#include "working_files.hh"

#include <llvm/Support/Path.h>

namespace ccls {
namespace {
bool stageDocument(WorkingFile *wf, int debounce, SemaManager *manager) {
  if (!wf || !g_config->index.staged || lookupExtension(wf->filename).first == LanguageId::Unknown)
    return false;
  static GroupMatch match(g_config->index.whitelist, g_config->index.blacklist);
  if (!match.matches(wf->filename) || wf->indexMatchesBuffer())
    return false;
  pipeline::schedulePreview(wf->filename);
  // A terminal index notification also releases diagnostics after a failed parse.
  if (debounce >= 0) {
    manager->onClose(wf->filename);
    wf->pendingDiagnostics = debounce;
  }
  return true;
}
} // namespace
void MessageHandler::edg_activeDocument(TextDocumentIdentifier &param) {
  std::string path = param.uri.getPath();
  if (auto *open = wfiles->getFile(path)) {
    if (wfiles->activeDocument != path && hasMemberCompiler())
      scheduleMemberCompletion(path, open->revision);
    wfiles->activeDocument = path;
    if (g_config->index.staged && !lookupExtension(path).second && open->scalarAttempt != wfiles->projectRevision) {
      open->scalarAttempt = wfiles->projectRevision;
      pipeline::scheduleScalarHover(path);
      if (!open->localPreview) pipeline::schedulePreview(path);
    }
    if (g_config->index.staged && lookupExtension(path).second) {
      if (!open->localPreview)
        pipeline::schedulePreview(path);
      else if ((open->headerInputsChanged || !open->indexMatchesBuffer()) && open->typeAttempt != wfiles->projectRevision) {
        open->typeAttempt = wfiles->projectRevision;
        open->typesPending = true;
        pipeline::scheduleTypes(path);
      }
    }
    LOG_V(1) << "prioritize active document " << path;
    pipeline::indexActive(path);
    manager->prioritizeDiag(path);
  }
}

void MessageHandler::textDocument_didChange(TextDocumentDidChangeParam &param) {
  std::string path = param.textDocument.uri.getPath();
  wfiles->onChange(param);
  if (g_config->index.onChange)
    pipeline::scheduleEdit(path);
  if (g_config->index.onChange && stageDocument(wfiles->getFile(path), g_config->diagnostics.onChange, manager))
    return;
  manager->onView(path);
  if (g_config->diagnostics.onChange >= 0)
    manager->scheduleDiag(path, g_config->diagnostics.onChange);
}

void MessageHandler::textDocument_didClose(TextDocumentParam &param) {
  std::string path = param.textDocument.uri.getPath();
  bool discard = false;
  if (g_config->index.onChange || g_config->index.staged)
    if (WorkingFile *wf = wfiles->getFile(path)) {
      auto disk = sharedFileContent(path);
      discard = !disk || *disk != wf->buffer_content;
    }
  wfiles->onClose(path, discard);
  pipeline::cancelEdit(path);
  manager->onClose(path);
  pipeline::removeCache(path);
  if (discard && g_config->index.onChange)
    pipeline::index(path, {}, IndexMode::OnChange, false);
}

void MessageHandler::textDocument_didOpen(DidOpenTextDocumentParam &param) {
  std::string path = param.textDocument.uri.getPath();
  wfiles->activeDocument = path;
  WorkingFile *wf = wfiles->onOpen(param.textDocument);
  if (hasMemberCompiler())
    scheduleMemberCompletion(path, wf->revision);
  QueryFile *file = findFile(path);
  bool changed = false;
  if (file) {
    if (auto content = pipeline::loadIndexedContent(path)) {
      changed = *content != wf->buffer_content;
      wf->setIndexContent(*content);
    }
    emitSkippedRanges(wf, *file);
    emitSemanticHighlight(db, wf, *file);
  }

  // Open documents take priority over background indexing, including headers.
  // The inferred command or a known owning translation unit supplies flags.
  auto [lang, header] = lookupExtension(path);
  if (lang != LanguageId::Unknown)
    pipeline::index(path, {}, changed ? IndexMode::OnChange : IndexMode::Open, false);
  if (header)
    project->indexRelated(path);

  if (!stageDocument(wf, g_config->diagnostics.onOpen, manager))
    manager->onView(path);

  // For the first few didOpen, sort indexer requests based on path similarity.
  if (++pipeline::stats.opened >= 5)
    return;
  std::unordered_map<std::string, int> dir2prio;
  {
    std::lock_guard lock(wfiles->mutex);
    for (auto &[f, wf] : wfiles->files) {
      std::string cur = lowerPathIfInsensitive(f);
      for (int pri = 1 << 20; !(cur = llvm::sys::path::parent_path(cur)).empty(); pri /= 2)
        dir2prio[cur] += pri;
    }
  }
  pipeline::indexerSort(dir2prio);
}

void MessageHandler::textDocument_didSave(TextDocumentParam &param) {
  const std::string &path = param.textDocument.uri.getPath();
  invalidateSharedFileContent(path);
  pipeline::cancelEdit(path);
  pipeline::index(path, {}, g_config->index.onChange ? IndexMode::OnChange : IndexMode::Normal, false);
  if (!stageDocument(wfiles->getFile(path), g_config->diagnostics.onSave, manager))
    manager->onSave(path);
}
} // namespace ccls
