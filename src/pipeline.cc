// Copyright 2017-2018 ccls Authors
// SPDX-License-Identifier: Apache-2.0

#include "pipeline.hh"

#include "cache_compression.hh"
#include "config.hh"
#include "log.hh"
#include "lsp.hh"
#include "message_handler.hh"
#include "pipeline.hh"
#include "platform.hh"
#include "project.hh"
#include "query.hh"
#include "sema_manager.hh"

#include <rapidjson/document.h>
#include <rapidjson/writer.h>

#include <llvm/Support/Path.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Process.h>
#include <llvm/Support/Threading.h>

#include <chrono>
#include <inttypes.h>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_set>
#ifndef _WIN32
#include <unistd.h>
#endif
using namespace llvm;
namespace chrono = std::chrono;

namespace ccls {
namespace {
struct PublishDiagnosticParam {
  DocumentUri uri;
  std::vector<Diagnostic> diagnostics;
};
REFLECT_STRUCT(PublishDiagnosticParam, uri, diagnostics);

constexpr char index_progress_token[] = "index";
struct WorkDoneProgressCreateParam {
  const char *token = index_progress_token;
};
REFLECT_STRUCT(WorkDoneProgressCreateParam, token);
} // namespace

void VFS::clear() {
  std::lock_guard lock(mutex);
  state.clear();
}

int VFS::loaded(const std::string &path) {
  std::lock_guard lock(mutex);
  return state[path].loaded;
}

bool VFS::stamp(const std::string &path, int64_t ts, int step) {
  std::lock_guard<std::mutex> lock(mutex);
  State &st = state[path];
  if (st.timestamp < ts || (st.timestamp == ts && st.step < step)) {
    st.timestamp = ts;
    st.step = step;
    return true;
  } else
    return false;
}

struct MessageHandler;
void standaloneInitialize(MessageHandler &, const std::string &root);

namespace pipeline {

std::atomic<bool> g_quit;
std::atomic<int64_t> loaded_ts{0}, request_id{0};
IndexStats stats;
std::atomic<int64_t> tick{0};

namespace {

struct IndexRequest {
  std::string path;
  std::vector<const char *> args;
  IndexMode mode;
  bool must_exist = false;
  RequestId id;
  int64_t ts = tick++;
  int prio = 0; // For didOpen sorting
  int min_reparse = 0;
};

std::mutex thread_mtx;
std::condition_variable no_active_threads;
int active_threads;

MultiQueueWaiter *main_waiter;
MultiQueueWaiter *indexer_waiter;
MultiQueueWaiter *stdout_waiter;
MultiQueueWaiter *preview_waiter;
ThreadedQueue<std::string> *preview_request;
ThreadedQueue<std::string> *type_request;
ThreadedQueue<std::string> *fresh_type_request;
ThreadedQueue<std::string> *scalar_request;
ThreadedQueue<InMessage> *on_request;
ThreadedQueue<IndexRequest> *index_request;
ThreadedQueue<IndexRequest> *open_request;
ThreadedQueue<IndexUpdate> *on_indexed;
ThreadedQueue<std::string> *for_stdout;
// Accessed only by the LSP event loop.
std::unordered_map<std::string, chrono::steady_clock::time_point> pending_edits;

struct InMemoryIndexFile {
  std::string content;
  IndexFile index;
};
std::shared_mutex g_index_mutex;
std::unordered_map<std::string, InMemoryIndexFile> g_index;

bool cacheInvalid(VFS *vfs, IndexFile *prev, const std::string &path, const std::vector<const char *> &args,
                  const std::optional<std::string> &from) {
  {
    std::lock_guard<std::mutex> lock(vfs->mutex);
    if (prev->mtime < vfs->state[path].timestamp) {
      LOG_V(1) << "timestamp changed for " << path << (from ? " (via " + *from + ")" : std::string());
      return true;
    }
  }

  // For inferred files, allow -o a a.cc -> -o b b.cc
  StringRef stem = sys::path::stem(path);
  int changed = -1, size = std::min(prev->args.size(), args.size());
  for (int i = 0; i < size; i++)
    if (strcmp(prev->args[i], args[i]) && sys::path::stem(args[i]) != stem) {
      changed = i;
      break;
    }
  if (changed < 0 && prev->args.size() != args.size())
    changed = size;
  if (changed >= 0)
    LOG_V(1) << "args changed for " << path << (from ? " (via " + *from + ")" : std::string())
             << "; old: " << (changed < prev->args.size() ? prev->args[changed] : "")
             << "; new: " << (changed < size ? args[changed] : "");
  return changed >= 0;
};

std::string appendSerializationFormat(const std::string &base) {
  switch (g_config->cache.format) {
  case SerializeFormat::Binary:
    return base + ".blob";
  case SerializeFormat::Json:
    return base + ".json";
  }
}

std::string getCachePath(std::string src) {
  if (g_config->cache.hierarchicalPath) {
    std::string ret = src[0] == '/' ? src.substr(1) : src;
#ifdef _WIN32
    std::replace(ret.begin(), ret.end(), ':', '@');
#endif
    return g_config->cache.directory + ret;
  }
  for (auto &[root, _] : g_config->workspaceFolders)
    if (StringRef(src).startswith(root)) {
      auto len = root.size();
      return g_config->cache.directory + escapeFileName(root.substr(0, len - 1)) + '/' +
             escapeFileName(src.substr(len));
    }
  return g_config->cache.directory + '@' +
         escapeFileName(g_config->fallbackFolder.substr(0, g_config->fallbackFolder.size() - 1)) + '/' +
         escapeFileName(src);
}

auto loadCacheBlob(const std::string &base) {
  auto mapped = llvm::MemoryBuffer::getFile(appendSerializationFormat(base) + ".lz4", false, false);
  return mapped ? decompressCache((*mapped)->getBuffer()) : std::nullopt;
}

std::unique_ptr<IndexFile> rawCacheLoad(const std::string &path) {
  if (g_config->cache.retainInMemory) {
    std::shared_lock lock(g_index_mutex);
    auto it = g_index.find(path);
    if (it != g_index.end()) {
      auto result = std::make_unique<IndexFile>(it->second.index);
      result->file_contents = it->second.content;
      return result;
    }
    if (g_config->cache.directory.empty())
      return nullptr;
  }

  std::string cache_path = getCachePath(path);
  auto unpacked = loadCacheBlob(cache_path);
  if (!unpacked)
    return nullptr;

  return ccls::deserialize(g_config->cache.format, path, unpacked->second, unpacked->first,
                           IndexFile::kMajorVersion);
}

// A shared header has one persisted owner. When many TUs encounter it on
// startup, read the record once to discover its owner. An atomic replacement
// (including one from another server) invalidates the remembered identity.
struct HeaderOwner {
  std::string path;
  sys::fs::file_status status;
};
std::mutex ownerMutex;
std::unordered_map<std::string, HeaderOwner> owners;

std::unique_ptr<IndexFile> loadOwnedHeader(const std::string &path, const std::string &owner) {
  if (g_config->cache.retainInMemory || g_config->cache.directory.empty())
    return rawCacheLoad(path);
  const auto blob = appendSerializationFormat(getCachePath(path)) + ".lz4";
  sys::fs::file_status status;
  if (sys::fs::status(blob, status))
    return {};
  {
    std::lock_guard lock(ownerMutex);
    auto it = owners.find(path);
    if (it != owners.end() && it->second.path != owner) {
      auto &saved = it->second.status;
      if (saved.getUniqueID() == status.getUniqueID() && saved.getSize() == status.getSize() &&
          saved.getLastModificationTime() == status.getLastModificationTime())
        return {};
    }
  }
  auto header = rawCacheLoad(path);
  if (header && header->import_file != owner) {
    std::lock_guard lock(ownerMutex);
    owners[path] = {header->import_file, status};
    return {};
  }
  return header;
}

std::mutex &getFileMutex(const std::string &path) {
  const int n_MUTEXES = 256;
  static std::mutex mutexes[n_MUTEXES];
  return mutexes[std::hash<std::string>()(path) % n_MUTEXES];
}

// Coalesce concurrent requests for the same TU and index mode. Different TUs
// cannot share a parsed header solely on the basis of compiler flags: macros
// and declarations before an include also affect its meaning.
std::shared_ptr<std::mutex> getParseMutex(const std::string &path, bool no_linkage) {
  static std::mutex mutex;
  static std::unordered_map<std::string, std::weak_ptr<std::mutex>> pending;
  std::lock_guard lock(mutex);
  auto &slot = pending[path + (no_linkage ? "\ninteractive" : "\nbackground")];
  auto result = slot.lock();
  if (!result)
    slot = result = std::make_shared<std::mutex>();
  return result;
}

bool indexer_Parse(SemaManager *completion, WorkingFiles *wfiles, Project *project, VFS *vfs,
                   const GroupMatch &matcher, IndexWorker worker) {
  const bool cache_only = worker == IndexWorker::Cache;
  auto opt_request = cache_only ? open_request->tryPopPriority() :
      worker == IndexWorker::Interactive ? index_request->tryPopPriority() : index_request->tryPopFront();
  if (!opt_request)
    return false;
  auto &request = *opt_request;
  bool loud = request.mode != IndexMode::OnChange;

  // Dummy one to trigger refresh semantic highlight.
  if (request.path.empty()) {
    IndexUpdate dummy;
    dummy.refresh = true;
    on_indexed->pushBack(std::move(dummy), false);
    return false;
  }

  struct RAII {
    bool forwarded = false;
    std::string path;
    uint64_t revision = 0;
    ~RAII() {
      if (forwarded)
        return;
      if (revision) {
        IndexUpdate update{};
        update.finishedPath = std::move(path);
        update.finishedRevision = revision;
        on_indexed->pushBack(std::move(update), true);
      }
      stats.completed++;
    }
  } raii;
  if (g_config->index.staged && request.mode != IndexMode::Background) {
    std::lock_guard lock(wfiles->mutex);
    if (auto *wf = wfiles->getFileUnlocked(request.path)) {
      raii.path = request.path;
      raii.revision = wf->revision;
    }
  }
  auto queue_parse = [&](int min_reparse) {
    request.min_reparse = min_reparse;
    raii.forwarded = true;
    index_request->pushBack(std::move(request), true);
  };
  if (!matcher.matches(request.path)) {
    LOG_IF_S(INFO, loud) << "skip " << request.path;
    return false;
  }

  Project::Entry entry = project->findEntry(request.path, true, request.must_exist);
  if (request.must_exist && entry.filename.empty())
    return true;
  if (request.args.size())
    entry.args = request.args;
  std::string path_to_index = entry.filename;
  std::unique_ptr<IndexFile> prev;

  bool deleted = request.mode == IndexMode::Delete,
       no_linkage = g_config->index.initialNoLinkage || request.mode != IndexMode::Background;
  auto parse_mutex = getParseMutex(path_to_index, no_linkage);
  std::unique_lock parse_lock(*parse_mutex, std::defer_lock);
  if (cache_only) {
    // Never block a cached tab switch on an unrelated slow parse or on a
    // second open of a translation unit that is already being parsed.
    if (!parse_lock.try_lock()) {
      queue_parse(0);
      return true;
    }
  } else {
    parse_lock.lock();
  }
  // Capture editor contents once. A dirty header changes every TU that includes
  // it, even when the file's on-disk timestamp has not changed.
  std::vector<std::pair<std::string, std::string>> remapped;
  uint64_t bufferGeneration;
  {
    std::lock_guard lock(wfiles->mutex);
    bufferGeneration = wfiles->projectRevision;
    for (auto &[path, file] : wfiles->files)
      remapped.emplace_back(path, file->buffer_content);
  }
  std::vector<std::pair<std::string, std::string>> dirty;
  for (auto &buffer : remapped) {
    auto disk = sharedFileContent(buffer.first);
    if (!disk || *disk != buffer.second)
      dirty.push_back(buffer);
  }
  if (!dirty.empty()) {
    std::lock_guard lock(vfs->mutex);
    for (const auto &buffer : dirty)
      vfs->state[buffer.first].step = 0;
  }
  int reparse = 0;
  if (deleted)
    reparse = 2;
  else if (request.mode != IndexMode::OnChange) {
    std::optional<int64_t> write_time = lastWriteTime(path_to_index);
    if (!write_time) {
      deleted = true;
    } else {
      if (vfs->stamp(path_to_index, *write_time, no_linkage ? 2 : 0))
        reparse = 1;
      if (request.path != path_to_index) {
        std::optional<int64_t> mtime1 = lastWriteTime(request.path);
        if (!mtime1)
          deleted = true;
        else if (vfs->stamp(request.path, *mtime1, no_linkage ? 2 : 0))
          reparse = 2;
      }
    }
  }

  if (request.mode == IndexMode::OnChange)
    reparse = 2;
  reparse = std::max(reparse, request.min_reparse);
  bool track = g_config->index.trackDependency > 1 ||
               (g_config->index.trackDependency == 1 &&
                (request.ts < loaded_ts || (request.mode == IndexMode::Open && !vfs->loaded(path_to_index))));
  if (!reparse && !track)
    return true;

  if (reparse < 2)
    do {
      std::unique_lock lock(getFileMutex(path_to_index));
      prev = rawCacheLoad(path_to_index);
      if (!prev || prev->no_linkage < no_linkage ||
          cacheInvalid(vfs, prev.get(), path_to_index, entry.args, std::nullopt))
        break;
      // An unsaved buffer has no meaningful filesystem timestamp. A cached
      // snapshot is reusable only for the same editor (or disk) contents.
      std::optional<std::string> current_content;
      for (const auto &buffer : remapped)
        if (buffer.first == path_to_index) {
          current_content = buffer.second;
          break;
        }
      if (!current_content)
        current_content = readContent(path_to_index);
      if (!current_content || *current_content != prev->file_contents)
        reparse = 2;
      for (const auto &buffer : dirty)
        if ((buffer.first == path_to_index && buffer.second != prev->file_contents) ||
            (buffer.first != path_to_index && prev->dependencies.count(internH(buffer.first)))) {
          reparse = 2;
          break;
        }
      if (track)
        for (const auto &dep : prev->dependencies) {
          if (auto mtime1 = lastWriteTime(dep.first.val().str())) {
            if (dep.second < *mtime1) {
              reparse = 2;
              LOG_V(1) << "timestamp changed for " << path_to_index << " via " << dep.first.val().str();
              break;
            }
          } else {
            reparse = 2;
            LOG_V(1) << "timestamp changed for " << path_to_index << " via " << dep.first.val().str();
            break;
          }
        }
      if (reparse == 0)
        return true;
      if (reparse == 2)
        break;

      if (vfs->loaded(path_to_index))
        return true;
      LOG_S(INFO) << "load cache for " << path_to_index;
      auto dependencies = prev->dependencies;
      auto restore_header = [&](const auto &dep) {
        std::string path = dep.first.val().str();
        std::lock_guard lock1(getFileMutex(path));
        if (vfs->loaded(path))
          return;
        auto header = loadOwnedHeader(path, path_to_index);
        // A header can depend on macros introduced earlier in its including
        // TU. Let the original TU validate and claim the record even if
        // another TU encounters the same header first on restart.
        if (!header || header->import_file != path_to_index || header->mtime < dep.second ||
            cacheInvalid(vfs, header.get(), path, entry.args, path_to_index) ||
            !vfs->stamp(path, dep.second, 1))
          return;
        {
          std::lock_guard lock2(vfs->mutex);
          VFS::State &st = vfs->state[path];
          if (st.loaded)
            return;
          st.loaded++;
          st.timestamp = header->mtime;
          if (header->no_linkage)
            st.step = 3;
        }
        IndexUpdate update = IndexUpdate::createDelta(nullptr, header.get());
        update.inputGeneration = bufferGeneration;
        on_indexed->pushBack(std::move(update), request.mode != IndexMode::Background);
        if (entry.id >= 0) {
          std::lock_guard lock2(project->mtx);
          project->root2folder[entry.root].path2entry_index[path] = entry.id;
        }
      };
      if (request.mode == IndexMode::Open) {
        // Make types declared in direct includes available to the first hover
        // or go-to-definition request released by the main file's update.
        lock.unlock();
        for (const auto &inc : prev->includes) {
          auto dep = dependencies.find(llvm::CachedHashStringRef(inc.resolved_path));
          if (dep != dependencies.end())
            restore_header(*dep);
        }
        lock.lock();
      }
      if (!vfs->loaded(path_to_index)) {
        IndexUpdate update = IndexUpdate::createDelta(nullptr, prev.get());
        update.inputGeneration = bufferGeneration;
        on_indexed->pushBack(std::move(update), request.mode != IndexMode::Background);
        std::lock_guard lock1(vfs->mutex);
        VFS::State &st = vfs->state[path_to_index];
        st.loaded++;
        if (prev->no_linkage)
          st.step = 2;
      }
      lock.unlock();
      for (const auto &dep : dependencies)
        restore_header(dep);
      return true;
    } while (0);

  if (cache_only && !deleted) {
    // The validation above may already have stamped this TU. Preserve the
    // decision when passing a miss to the parser so the request cannot vanish.
    queue_parse(std::max(reparse, 1));
    return true;
  }
  if (reparse == 2 && !deleted) {
    std::lock_guard lock(vfs->mutex);
    vfs->state[path_to_index].step = 0;
    vfs->state[request.path].step = 0;
  }
  std::vector<std::unique_ptr<IndexFile>> indexes;
  std::unordered_set<std::string> index_inputs{path_to_index};
  int n_errs = 0;
  std::string first_error;
  if (deleted) {
    indexes.push_back(std::make_unique<IndexFile>(request.path, "", false));
    if (request.path != path_to_index)
      indexes.push_back(std::make_unique<IndexFile>(path_to_index, "", false));
  } else {
    bool ok;
    LOG_S(INFO) << (worker == IndexWorker::Interactive ? "interactive index start " : "index start ") << path_to_index;
    bool collectWarnings = raii.revision && path_to_index == request.path && request.args.empty() &&
        (g_config->diagnostics.onOpen >= 0 || g_config->diagnostics.onChange >= 0 || g_config->diagnostics.onSave >= 0);
    auto result = idx::index(wfiles, vfs, entry.directory, path_to_index, entry.args, dirty, no_linkage,
                             ok, request.path, collectWarnings);
    indexes = std::move(result.indexes);
    n_errs = result.n_errs;
    first_error = std::move(result.first_error);

    if (!ok) {
      if (request.id.valid()) {
        ResponseError err;
        err.code = ErrorCode::InternalError;
        err.message = "failed to index " + path_to_index;
        pipeline::replyError(request.id, err);
      }
      return true;
    }

    // A long EDG parse may finish after the user has edited one of its inputs.
    // Never publish or cache that stale result; queue the latest snapshot.
    for (const auto &index : indexes) {
      index_inputs.insert(index->path);
      for (const auto &dep : index->dependencies)
        index_inputs.insert(dep.first.val().str());
    }
    bool changed = false;
    std::vector<std::pair<std::string, std::string>> compare_to_disk;
    {
      std::lock_guard lock(wfiles->mutex);
      for (const auto &buffer : remapped) {
        if (!index_inputs.count(buffer.first))
          continue;
        auto it = wfiles->files.find(buffer.first);
        if (it == wfiles->files.end())
          compare_to_disk.push_back(buffer);
        else if (it->second->buffer_content != buffer.second) {
          changed = true;
          break;
        } else if (std::none_of(dirty.begin(), dirty.end(), [&](const auto &d) { return d.first == buffer.first; })) {
          // Clean tabs were read normally by EDG. Check that the disk input
          // still agrees with the editor before publishing this snapshot.
          compare_to_disk.push_back(buffer);
        }
      }
      if (!changed)
        for (const auto &[path, file] : wfiles->files)
          if (index_inputs.count(path) &&
              std::none_of(remapped.begin(), remapped.end(), [&](const auto &buffer) { return buffer.first == path; }))
            compare_to_disk.emplace_back(path, file->buffer_content);
    }
    // Opening or closing a clean header does not change the parser's input.
    for (const auto &[path, content] : compare_to_disk)
      if (auto disk = sharedFileContent(path); !disk || *disk != content) {
        changed = true;
        break;
      }
    if (changed) {
      {
        std::lock_guard lock(vfs->mutex);
        for (const auto &path : index_inputs) {
          vfs->state[path].timestamp = 0;
          vfs->state[path].step = 0;
        }
      }
      raii.revision = 0;
      pipeline::index(request.path, request.args, request.mode, request.must_exist, request.id);
      return true;
    }
    if (collectWarnings) {
      std::lock_guard lock(wfiles->mutex);
      auto *wf = wfiles->getFileUnlocked(request.path);
      if (wf && wf->revision == raii.revision && wfiles->projectRevision == bufferGeneration)
        completion->storeDiagnostics(request.path, bufferGeneration, std::move(result.diagnosticSarif));
    }
  }

  if (loud || n_errs) {
    std::string line;
    SmallString<64> tmp;
    SmallString<256> msg;
    (Twine(deleted ? "delete " : "parse ") + path_to_index).toVector(msg);
    if (n_errs)
      msg += " error:" + std::to_string(n_errs) + ' ' + first_error;
    if (LOG_V_ENABLED(1)) {
      msg += "\n ";
      for (const char *arg : entry.args)
        (msg += ' ') += arg;
    }
    LOG_S(INFO) << std::string_view(msg.data(), msg.size());
  }

  for (std::unique_ptr<IndexFile> &curr : indexes) {
    std::string path = curr->path;
    if (!matcher.matches(path)) {
      LOG_IF_S(INFO, loud) << "skip index for " << path;
      continue;
    }

    if (!deleted)
      LOG_IF_S(INFO, loud) << "store index for " << path << " (delta: " << !!prev << ")";
    {
      std::lock_guard lock(getFileMutex(path));
      int loaded = vfs->loaded(path), retain = g_config->cache.retainInMemory;
      if (loaded)
        prev = rawCacheLoad(path);
      else
        prev.reset();
      if (retain > 0 && retain <= loaded + 1) {
        std::lock_guard lock(g_index_mutex);
        auto it = g_index.insert_or_assign(path, InMemoryIndexFile{curr->file_contents, *curr});
        std::string().swap(it.first->second.index.file_contents);
      }
      bool dirty_input = false;
      for (const auto &buffer : dirty)
        if (index_inputs.count(buffer.first) &&
            !(curr->path == path_to_index && buffer.first == path_to_index)) {
          dirty_input = true;
          break;
        }
      if (g_config->cache.directory.size() && (!dirty_input || deleted)) {
        std::string cache_path = getCachePath(path);
        if (deleted) {
          (void)sys::fs::remove(appendSerializationFormat(cache_path) + ".lz4");
        } else {
          if (g_config->cache.hierarchicalPath)
            sys::fs::create_directories(sys::path::parent_path(cache_path, sys::path::Style::posix), true);
          if (auto blob = compressCache(curr->file_contents, serialize(g_config->cache.format, *curr)))
            if (auto err = llvm::writeToOutput(appendSerializationFormat(cache_path) + ".lz4", [&](llvm::raw_ostream &out) { out << *blob; return llvm::Error::success(); }))
              LOG_S(ERROR) << "cache write failed for " << path << ": " << llvm::toString(std::move(err));
        }
      }
      auto delta = IndexUpdate::createDelta(prev.get(), curr.get());
      delta.inputGeneration = bufferGeneration;
      on_indexed->pushBack(std::move(delta), request.mode != IndexMode::Background);
      {
        std::lock_guard lock1(vfs->mutex);
        vfs->state[path].loaded++;
      }
      if (entry.id >= 0) {
        std::lock_guard lock(project->mtx);
        auto &folder = project->root2folder[entry.root];
        for (auto &dep : curr->dependencies)
          folder.path2entry_index[dep.first.val().str()] = entry.id;
      }
    }
  }

  return true;
}

void quit(SemaManager &manager) {
  g_quit.store(true, std::memory_order_relaxed);
  manager.quit();
  {
    std::scoped_lock lock(preview_request->mutex_, type_request->mutex_, fresh_type_request->mutex_, scalar_request->mutex_);
  }
  preview_waiter->cv.notify_all();

  {
    std::scoped_lock lock(index_request->mutex_, open_request->mutex_);
  }
  indexer_waiter->cv.notify_all();
  {
    std::lock_guard lock(for_stdout->mutex_);
  }
  stdout_waiter->cv.notify_one();
  std::unique_lock lock(thread_mtx);
  no_active_threads.wait(lock, [] { return !active_threads; });
}

} // namespace

void threadEnter() {
  std::lock_guard lock(thread_mtx);
  active_threads++;
}

void threadLeave() {
  std::lock_guard lock(thread_mtx);
  if (!--active_threads)
    no_active_threads.notify_one();
}

void init() {
  main_waiter = new MultiQueueWaiter;
  on_request = new ThreadedQueue<InMessage>(main_waiter);
  on_indexed = new ThreadedQueue<IndexUpdate>(main_waiter);

  indexer_waiter = new MultiQueueWaiter;
  index_request = new ThreadedQueue<IndexRequest>(indexer_waiter);
  open_request = new ThreadedQueue<IndexRequest>(indexer_waiter);

  preview_waiter = new MultiQueueWaiter;
  preview_request = new ThreadedQueue<std::string>(preview_waiter);
  type_request = new ThreadedQueue<std::string>(preview_waiter);
  fresh_type_request = new ThreadedQueue<std::string>(preview_waiter);
  scalar_request = new ThreadedQueue<std::string>(preview_waiter);
  stdout_waiter = new MultiQueueWaiter;
  for_stdout = new ThreadedQueue<std::string>(stdout_waiter);
}

void scheduleTypes(const std::string &path, bool fresh) {
  auto *queue = fresh ? fresh_type_request : type_request;
  if (!queue->promotePriority([&](const std::string &queued) { return queued == path; }))
    queue->push<&std::deque<std::string>::push_front>(std::string(path), true);
}

void schedulePreview(const std::string &path) {
  if (!preview_request->promotePriority([&](const std::string &queued) { return queued == path; }))
    preview_request->push<&std::deque<std::string>::push_front>(std::string(path), true);
}

void scheduleScalarHover(const std::string &path) {
#ifdef EDGLS_HOVER_PREPROCESSOR
  if (!scalar_request->promotePriority([&](const std::string &queued) { return queued == path; }))
    scalar_request->push<&std::deque<std::string>::push_front>(std::string(path), true);
#endif
}

struct CursorRequests {
  uint64_t revision = 0, generation = 0;
  std::vector<Position> positions;
};
std::mutex cursorMutex;
std::unordered_map<std::string, CursorRequests> cursorRequests;
void requestHover(const std::string &path, uint64_t revision, uint64_t generation, Position pos) {
  std::lock_guard lock(cursorMutex);
  auto &pending = cursorRequests[path];
  if (pending.revision != revision || pending.generation != generation)
    pending = {revision, generation, {}};
  if (pending.positions.size() < 32 && std::find(pending.positions.begin(), pending.positions.end(), pos) == pending.positions.end())
    pending.positions.push_back(pos);
}

enum class PreviewPass { Source, Types, FreshTypes, Scalar };
struct PreviewWorker {
  Project *project;
  WorkingFiles *wfiles;
  PreviewPass pass;
};

void *previewMain(void *arg) {
  std::unique_ptr<PreviewWorker> worker(static_cast<PreviewWorker *>(arg));
  auto [project, wfiles, pass] = *worker;
  bool types = pass != PreviewPass::Source;
  bool fresh = pass == PreviewPass::FreshTypes;
  bool scalarOnly = pass == PreviewPass::Scalar;
  set_thread_name(fresh ? "fresh-type-preview" : types ? "type-preview" : "syntax-preview");
  if (fresh)
    setBackgroundIndexerPriority();
  if (!types)
    primeSyntaxPreview();
  auto *queue = scalarOnly ? scalar_request : fresh ? fresh_type_request : types ? type_request : preview_request;
  while (!g_quit.load(std::memory_order_relaxed)) {
    auto path = queue->tryPopPriority();
    if (!path) {
      preview_waiter->wait(g_quit, queue);
      continue;
    }
    std::string source;
    uint64_t revision, projectRevision = 0;
    std::vector<std::pair<std::string, std::string>> otherBuffers;
    {
      std::lock_guard lock(wfiles->mutex);
      auto *wf = wfiles->getFileUnlocked(*path);
      if (!wf)
        continue;
      source = wf->buffer_content;
      revision = wf->revision;
      if (types) {
        projectRevision = wfiles->projectRevision;
        for (auto &[name, open] : wfiles->files)
          if (name != *path)
            otherBuffers.emplace_back(name, open->buffer_content);
      }
    }
    std::vector<std::pair<std::string, std::string>> dirtyFiles;
    bool newFile = false;
    for (auto &[name, contents] : otherBuffers) {
      auto disk = sharedFileContent(name);
      if (!disk) {
        // An unsaved new file could change an include search or __has_include.
        newFile = true;
        break;
      }
      if (*disk != contents)
        dirtyFiles.emplace_back(std::move(name), std::move(contents));
    }
    IndexUpdate update{};
    if (!newFile) {
      auto entry = project->findEntry(*path, false, false);
      HoverQueries cursor{
        [&] {
          std::lock_guard lock(cursorMutex);
          auto it = cursorRequests.find(*path);
          if (it == cursorRequests.end() || it->second.revision != revision || it->second.generation != projectRevision)
            return std::vector<Position>{};
          auto positions = std::move(it->second.positions);
          cursorRequests.erase(it);
          return positions;
        },
        [&](std::shared_ptr<SyntaxPreview> answers) {
          IndexUpdate partial{};
          partial.cursorOnly = true;
          partial.preview = std::move(answers);
          on_indexed->pushBack(std::move(partial), true);
        }
      };
      update.preview = buildSyntaxPreview(*path, revision, source, entry.args, projectRevision, dirtyFiles, fresh, update.needsFreshTypes, scalarOnly, types && !scalarOnly ? &cursor : nullptr);
    }
    update.scalarOnly = scalarOnly;
    if (types && !update.preview) {
      // Wake queries that were waiting to see whether this compiler and its
      // PCH could supply a missing target. The normal EDG answer still applies.
      update.preview = std::make_shared<SyntaxPreview>();
      update.preview->path = *path;
      update.preview->revision = revision;
      update.preview->projectRevision = projectRevision;
    }
    if (update.preview)
      on_indexed->pushBack(std::move(update), true);
  }
  threadLeave();
  return nullptr;
}

void startPreviewWorkers(Project *project, WorkingFiles *wfiles) {
  for (auto pass : {PreviewPass::Source, PreviewPass::Types, PreviewPass::FreshTypes})
    spawnThread(previewMain, new PreviewWorker{project, wfiles, pass});
#ifdef EDGLS_HOVER_PREPROCESSOR
  spawnThread(previewMain, new PreviewWorker{project, wfiles, PreviewPass::Scalar});
#endif
}

void indexer_Main(SemaManager *manager, VFS *vfs, Project *project, WorkingFiles *wfiles, IndexWorker worker) {
  GroupMatch matcher(g_config->index.whitelist, g_config->index.blacklist);
  while (!g_quit.load(std::memory_order_relaxed))
    if (!indexer_Parse(manager, wfiles, project, vfs, matcher, worker))
      if (worker == IndexWorker::Cache ? open_request->waitForPriority(g_quit) :
          worker == IndexWorker::Interactive ? index_request->waitForPriority(g_quit) :
                                               indexer_waiter->wait(g_quit, index_request))
        break;
}

void indexerSort(const std::unordered_map<std::string, int> &dir2prio) {
  index_request->apply([&](std::deque<IndexRequest> &q) {
    for (IndexRequest &request : q) {
      std::string cur = lowerPathIfInsensitive(request.path);
      while (!(cur = llvm::sys::path::parent_path(cur)).empty()) {
        auto it = dir2prio.find(cur);
        if (it != dir2prio.end()) {
          request.prio = it->second;
          LOG_V(3) << "set priority " << request.prio << " to " << request.path;
          break;
        }
      }
    }
    std::stable_sort(q.begin(), q.end(), [](auto &l, auto &r) { return l.prio > r.prio; });
  });
}

void main_OnIndexed(DB *db, WorkingFiles *wfiles, IndexUpdate *update) {
  if (update->refresh) {
    LOG_S(INFO) << "loaded project. Refresh semantic highlight for all working file.";
    std::lock_guard lock(wfiles->mutex);
    for (auto &[f, wf] : wfiles->files) {
      std::string path = lowerPathIfInsensitive(f);
      if (db->name2file_id.find(path) == db->name2file_id.end())
        continue;
      QueryFile &file = db->files[db->name2file_id[path]];
      emitSemanticHighlight(db, wf.get(), file);
    }
    if (g_config->client.semanticTokensRefresh) {
      std::optional<bool> param;
      request("workspace/semanticTokens/refresh", param);
    }
    return;
  }

  db->applyIndexUpdate(update);

  // Update indexed content, skipped ranges, and semantic highlighting.
  if (update->files_def_update) {
    auto &def_u = *update->files_def_update;
    if (WorkingFile *wfile = wfiles->getFile(def_u.first.path)) {
      wfile->setIndexContent(def_u.second);
      QueryFile &file = db->files[update->file_id];
      emitSkippedRanges(wfile, file);
      emitSemanticHighlight(db, wfile, file);
      if (g_config->client.semanticTokensRefresh) {
        // Return filename, even if the spec indicates params is none.
        TextDocumentIdentifier param;
        param.uri = DocumentUri::fromPath(wfile->filename);
        request("workspace/semanticTokens/refresh", param);
      }
    }
  }
}

void launchStdin() {
  threadEnter();
  std::thread([]() {
    set_thread_name("stdin");
    std::string str;
    const std::string_view kContentLength("Content-Length: ");
    bool received_exit = false;
    while (true) {
      int len = 0;
      str.clear();
      while (true) {
        int c = getchar();
        if (c == EOF)
          goto quit;
        if (c == '\n') {
          if (str.empty())
            break;
          if (!str.compare(0, kContentLength.size(), kContentLength))
            len = atoi(str.c_str() + kContentLength.size());
          str.clear();
        } else if (c != '\r') {
          str += c;
        }
      }

      str.resize(len);
      for (int i = 0; i < len; ++i) {
        int c = getchar();
        if (c == EOF)
          goto quit;
        str[i] = c;
      }

      auto message = std::make_unique<char[]>(len);
      std::copy(str.begin(), str.end(), message.get());
      auto document = std::make_unique<rapidjson::Document>();
      document->Parse(message.get(), len);
      assert(!document->HasParseError());

      JsonReader reader{document.get()};
      if (!reader.m->HasMember("jsonrpc") || std::string((*reader.m)["jsonrpc"].GetString()) != "2.0")
        break;
      RequestId id;
      std::string method;
      reflectMember(reader, "id", id);
      reflectMember(reader, "method", method);
      if (id.valid())
        LOG_V(2) << "receive RequestMessage: " << id.value << " " << method;
      else
        LOG_V(2) << "receive NotificationMessage " << method;
      if (method.empty())
        continue;
      received_exit = method == "exit";
      // g_config is not available before "initialize". Use 0 in that case.
      on_request->pushBack(
          {id, std::move(method), std::move(message), std::move(document),
           chrono::steady_clock::now() + chrono::milliseconds(g_config ? g_config->request.timeout : 0)});

      if (received_exit)
        break;
    }

  quit:
    if (!received_exit) {
      const std::string_view str("{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}");
      auto message = std::make_unique<char[]>(str.size());
      std::copy(str.begin(), str.end(), message.get());
      auto document = std::make_unique<rapidjson::Document>();
      document->Parse(message.get(), str.size());
      on_request->pushBack(
          {RequestId(), std::string("exit"), std::move(message), std::move(document), chrono::steady_clock::now()});
    }
    threadLeave();
  }).detach();
}

void launchStdout() {
  threadEnter();
  std::thread([]() {
    set_thread_name("stdout");

    while (true) {
      std::vector<std::string> messages = for_stdout->dequeueAll();
      for (auto &s : messages) {
        llvm::outs() << "Content-Length: " << s.size() << "\r\n\r\n" << s;
        llvm::outs().flush();
      }
      if (stdout_waiter->wait(g_quit, for_stdout))
        break;
    }
    threadLeave();
  }).detach();
}

void mainLoop() {
  Project project;
  WorkingFiles wfiles;
  VFS vfs;

  SemaManager manager(
      &project, &wfiles,
      [](const std::string &path, std::vector<Diagnostic> diagnostics) {
        PublishDiagnosticParam params;
        params.uri = DocumentUri::fromPath(path);
        params.diagnostics = std::move(diagnostics);
        notify("textDocument/publishDiagnostics", params);
      },
      [](const RequestId &id) {
        if (id.valid()) {
          ResponseError err;
          err.code = ErrorCode::InternalError;
          err.message = "drop older completion request";
          replyError(id, err);
        }
      });

  DB db;

  // Setup shared references.
  MessageHandler handler;
  handler.db = &db;
  handler.project = &project;
  handler.vfs = &vfs;
  handler.wfiles = &wfiles;
  handler.manager = &manager;

  bool work_done_created = false, in_progress = false;
  bool has_indexed = false;
  int64_t last_completed = 0;
  std::deque<InMessage> backlog;
  StringMap<std::deque<InMessage *>> path2backlog;
  while (true) {
    if (backlog.size()) {
      auto now = chrono::steady_clock::now();
      handler.overdue = true;
      while (backlog.size()) {
        if (backlog[0].backlog_path.size()) {
          if (now < backlog[0].deadline)
            break;
          handler.run(backlog[0]);
          path2backlog[backlog[0].backlog_path].pop_front();
        }
        backlog.pop_front();
      }
      handler.overdue = false;
    }

    std::vector<InMessage> messages = on_request->dequeueAll();
    bool did_work = messages.size();
    for (InMessage &message : messages)
      try {
        handler.run(message);
      } catch (NotIndexed &ex) {
        backlog.push_back(std::move(message));
        backlog.back().backlog_path = ex.path;
        path2backlog[ex.path].push_back(&backlog.back());
      }

    // If the "exit" notification has been received, clear all index requests
    // to make indexers stop in time.
    if (g_quit.load(std::memory_order_relaxed)) {
      index_request->apply([&](std::deque<IndexRequest> &q) {
        q.clear();
      });
    }

    auto next_edit = chrono::steady_clock::time_point::max();
    auto now = chrono::steady_clock::now();
    for (auto it = pending_edits.begin(); it != pending_edits.end();) {
      if (it->second <= now) {
        index(it->first, {}, IndexMode::OnChange, false);
        it = pending_edits.erase(it);
      } else {
        next_edit = std::min(next_edit, it->second);
        ++it;
      }
    }

    bool indexed = false;
    for (int i = 20; i--;) {
      // Yield between database updates when an editor message has arrived.
      // Always consume one update so a busy client cannot starve the index.
      if (i != 19 && !on_request->isEmpty())
        break;
      std::optional<IndexUpdate> update = on_indexed->tryPopFront();
      if (!update)
        break;
      did_work = true;
      std::string path;
      int diagnosticDelay = -1;
      if (update->finishedRevision) {
        auto *wf = wfiles.getFile(update->finishedPath);
        if (wf && wf->revision == update->finishedRevision && wf->pendingDiagnostics >= 0) {
          manager.scheduleDiag(wf->filename, wf->pendingDiagnostics);
          wf->pendingDiagnostics = -1;
        }
        continue;
      }
      if (update->preview) {
        path = update->preview->path;
        auto *wf = wfiles.getFile(path);
        if (!wf || wf->revision != update->preview->revision)
          continue;
        if (update->cursorOnly) {
          if (update->preview->projectRevision != wfiles.projectRevision) continue;
          wf->cursorHovers = std::move(update->preview);
        } else if (update->scalarOnly) {
          if (update->preview->projectRevision != wfiles.projectRevision) continue;
          wf->scalarPreview = std::move(update->preview);
        } else if (update->preview->projectRevision) {
          if (update->preview->projectRevision == wfiles.projectRevision) {
            wf->typeAttempt = wfiles.projectRevision;
            wf->typesPending = false;
            wf->needsFreshTypes = update->needsFreshTypes;
            if (!update->preview->tokens.empty())
              wf->preview = std::move(update->preview);
          }
        } else {
          wf->lineComments = std::move(update->preview->lineComments);
          wf->localPreview = update->preview;
          if ((!wf->headerInputsChanged && wf->indexMatchesBuffer()) || (wf->preview && wf->preview->projectRevision))
            continue;
          wf->preview = std::move(update->preview);
          // A background header can require parsing an entire owning TU. Its
          // own focus or navigation request schedules that work when needed.
          if ((wfiles.activeDocument == path || !lookupExtension(path).second) &&
              wf->typeAttempt != wfiles.projectRevision) {
            wf->typeAttempt = wfiles.projectRevision;
            wf->typesPending = true;
            scheduleTypes(path);
          }
        }
        if (!wf->indexMatchesBuffer() && g_config->client.semanticTokensRefresh) {
          std::optional<bool> param;
          request("workspace/semanticTokens/refresh", param);
        }
      } else {
        indexed = true;
        main_OnIndexed(&db, &wfiles, &*update);
        if (update->files_def_update) {
          path = update->files_def_update->first.path;
          auto *wf = wfiles.getFile(path);
          if (wf && update->inputGeneration == wfiles.projectRevision)
            wf->headerInputsChanged = false;
          if (wf && wf->indexMatchesBuffer()) {
            if (wf->preview && !wf->preview->projectRevision)
              wf->preview.reset();
            if (wf->pendingDiagnostics >= 0) {
              diagnosticDelay = wf->pendingDiagnostics;
              wf->pendingDiagnostics = -1;
            }
          }
        }
      }
      if (!path.empty()) {
        auto it = path2backlog.find(path);
        if (it != path2backlog.end()) {
          auto &waiting = it->second;
          for (auto p = waiting.begin(); p != waiting.end();) {
            try {
              handler.run(**p);
              (*p)->backlog_path.clear();
              p = waiting.erase(p);
            } catch (const NotIndexed &) {
              ++p;
            }
          }
          if (waiting.empty())
            path2backlog.erase(it);
        }
        if (diagnosticDelay >= 0)
          manager.scheduleDiag(path, diagnosticDelay);
      }
    }

    int64_t completed = stats.completed.load(std::memory_order_relaxed);
    if (completed != last_completed) {
      if (!work_done_created) {
        WorkDoneProgressCreateParam param;
        request("window/workDoneProgress/create", param);
        work_done_created = true;
      }

      int64_t enqueued = stats.enqueued.load(std::memory_order_relaxed);
      if (completed != enqueued) {
        if (!in_progress) {
          WorkDoneProgressParam param;
          param.token = index_progress_token;
          param.value.kind = "begin";
          param.value.title = "indexing";
          notify("$/progress", param);
          in_progress = true;
        }
        int64_t last_idle = stats.last_idle.load(std::memory_order_relaxed);
        WorkDoneProgressParam param;
        param.token = index_progress_token;
        param.value.kind = "report";
        param.value.message = (Twine(completed - last_idle) + "/" + Twine(enqueued - last_idle)).str();
        param.value.percentage = 100 * (completed - last_idle) / (enqueued - last_idle);
        notify("$/progress", param);
      } else if (in_progress) {
        stats.last_idle.store(enqueued, std::memory_order_relaxed);
        WorkDoneProgressParam param;
        param.token = index_progress_token;
        param.value.kind = "end";
        notify("$/progress", param);
        in_progress = false;
      }
      last_completed = completed;
    }

    if (did_work) {
      has_indexed |= indexed;
      if (g_quit.load(std::memory_order_relaxed))
        break;
    } else {
      if (has_indexed) {
        freeUnusedMemory();
        has_indexed = false;
      }
      if (!backlog.empty())
        next_edit = std::min(next_edit, backlog[0].deadline);
      if (next_edit == chrono::steady_clock::time_point::max())
        main_waiter->wait(g_quit, on_indexed, on_request);
      else
        main_waiter->waitUntil(next_edit, on_indexed, on_request);
    }
  }

  quit(manager);
}

void standalone(const std::string &root) {
  Project project;
  WorkingFiles wfiles;
  VFS vfs;
  SemaManager manager(
      nullptr, nullptr, [](const std::string &, const std::vector<Diagnostic> &) {}, [](const RequestId &id) {});

  MessageHandler handler;
  handler.project = &project;
  handler.wfiles = &wfiles;
  handler.vfs = &vfs;
  handler.manager = &manager;

  standaloneInitialize(handler, root);
  bool tty = sys::Process::StandardOutIsDisplayed();

  if (tty) {
    int entries = 0;
    for (auto &[_, folder] : project.root2folder)
      entries += folder.entries.size();
    printf("entries:   %4d\n", entries);
  }
  while (1) {
    (void)on_indexed->dequeueAll();
    int64_t enqueued = stats.enqueued, completed = stats.completed;
    if (tty) {
      printf("\rcompleted: %4" PRId64 "/%" PRId64, completed, enqueued);
      fflush(stdout);
    }
    if (completed == enqueued)
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  if (tty)
    puts("");
  quit(manager);
}

void index(const std::string &path, const std::vector<const char *> &args, IndexMode mode, bool must_exist,
           RequestId id) {
  // Queued edits read the latest working buffer when a worker takes them.
  if (mode == IndexMode::OnChange && !id.valid() && index_request->promotePriority([&](const IndexRequest &req) {
        return req.mode == mode && req.path == path && !req.id.valid();
      }))
    return;
  if (!path.empty())
    stats.enqueued++;
  auto *queue = mode == IndexMode::Open && g_config->index.interactiveThreads > 0 ? open_request : index_request;
  queue->pushBack({path, args, mode, must_exist, std::move(id)}, mode != IndexMode::Background);
}

void indexActive(const std::string &path) {
  if (path.empty())
    return;
  std::string key = lowerPathIfInsensitive(path);
  // didOpen already queues this file. Move its pending request to the front
  // rather than starting a duplicate parse if a worker has already taken it.
  auto matches = [&](const IndexRequest &request) {
    return lowerPathIfInsensitive(request.path) == key;
  };
  if (g_config->index.staged) {
    preview_request->promotePriority([&](const std::string &p) { return p == path; });
    type_request->promotePriority([&](const std::string &p) { return p == path; });
    fresh_type_request->promotePriority([&](const std::string &p) { return p == path; });
  }
  open_request->promotePriority(matches);
  index_request->promotePriority(matches);
}

void scheduleEdit(const std::string &path) {
  pending_edits[path] = chrono::steady_clock::now() + chrono::milliseconds(100);
}

void cancelEdit(const std::string &path) {
  { std::lock_guard lock(cursorMutex); cursorRequests.erase(path); }
  pending_edits.erase(path);
}

void removeCache(const std::string &path) {
  if (g_config->cache.directory.size()) {
    std::lock_guard lock(g_index_mutex);
    g_index.erase(path);
  }
}

std::optional<std::string> loadIndexedContent(const std::string &path) {
  if (g_config->cache.retainInMemory) {
    std::shared_lock lock(g_index_mutex);
    auto it = g_index.find(path);
    if (it != g_index.end())
      return it->second.content;
  }
  if (g_config->cache.directory.empty())
    return {};
  std::lock_guard lock(getFileMutex(path));
  if (auto unpacked = loadCacheBlob(getCachePath(path)))
    return std::move(unpacked->first);
  return {};
}

void notifyOrRequest(const char *method, bool request, const std::function<void(JsonWriter &)> &fn) {
  rapidjson::StringBuffer output;
  rapidjson::Writer<rapidjson::StringBuffer> w(output);
  w.StartObject();
  w.Key("jsonrpc");
  w.String("2.0");
  w.Key("method");
  w.String(method);
  if (request) {
    w.Key("id");
    w.Int64(request_id.fetch_add(1, std::memory_order_relaxed));
  }
  w.Key("params");
  JsonWriter writer(&w);
  fn(writer);
  w.EndObject();
  LOG_V(2) << (request ? "RequestMessage: " : "NotificationMessage: ") << method;
  for_stdout->pushBack(output.GetString());
}

static void reply(const RequestId &id, const char *key, const std::function<void(JsonWriter &)> &fn) {
  rapidjson::StringBuffer output;
  rapidjson::Writer<rapidjson::StringBuffer> w(output);
  w.StartObject();
  w.Key("jsonrpc");
  w.String("2.0");
  w.Key("id");
  switch (id.type) {
  case RequestId::kNone:
    w.Null();
    break;
  case RequestId::kInt:
    w.Int64(atoll(id.value.c_str()));
    break;
  case RequestId::kString:
    w.String(id.value.c_str(), id.value.size());
    break;
  }
  w.Key(key);
  JsonWriter writer(&w);
  fn(writer);
  w.EndObject();
  if (id.valid())
    LOG_V(2) << "respond to RequestMessage: " << id.value;
  for_stdout->pushBack(output.GetString());
}

void reply(const RequestId &id, const std::function<void(JsonWriter &)> &fn) { reply(id, "result", fn); }

void replyError(const RequestId &id, const std::function<void(JsonWriter &)> &fn) { reply(id, "error", fn); }
} // namespace pipeline
} // namespace ccls
