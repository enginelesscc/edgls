// Copyright 2017-2018 ccls Authors
// SPDX-License-Identifier: Apache-2.0

#include "working_files.hh"
#include "project.hh"

#include "config.hh"
#include "log.hh"
#include "position.hh"

#include <llvm/ADT/StringRef.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <numeric>
namespace chrono = std::chrono;

using namespace llvm;

namespace ccls {
Position getPositionForOffset(const std::string &content, int offset) {
  Position pos{};
  for (int i = 0; i < offset && size_t(i) < content.size(); ++i) {
    auto c = static_cast<unsigned char>(content[i]);
    if (c == '\n') {
      ++pos.line;
      pos.character = 0;
    } else if ((c & 0xc0) != 0x80)
      pos.character += c >= 0xf0 ? 2 : 1;
  }
  return pos;
}

namespace {

// When finding a best match of buffer line and index line, limit the max edit
// distance.
constexpr int kMaxDiff = 20;
// Don't align index line to buffer line if one of the lengths is larger than
// |kMaxColumnAlignSize|.
constexpr int kMaxColumnAlignSize = 200;

std::vector<std::string> toLines(const std::string &c) {
  std::vector<std::string> ret;
  int last = 0, e = c.size();
  for (int i = 0; i < e; i++)
    if (c[i] == '\n') {
      ret.emplace_back(&c[last], i - last - (i && c[i - 1] == '\r'));
      last = i + 1;
    }
  if (last < e)
    ret.emplace_back(&c[last], e - last);
  return ret;
}

// Computes the edit distance of strings [a,a+la) and [b,b+lb) with Eugene W.
// Myers' O(ND) diff algorithm.
// Costs: insertion=1, deletion=1, no substitution.
// If the distance is larger than threshold, returns threshould + 1.
int myersDiff(const char *a, int la, const char *b, int lb, int threshold) {
  assert(threshold <= kMaxDiff);
  static int v_static[2 * kMaxColumnAlignSize + 2];
  const char *ea = a + la, *eb = b + lb;
  // Strip prefix
  for (; a < ea && b < eb && *a == *b; a++, b++) {
  }
  // Strip suffix
  for (; a < ea && b < eb && ea[-1] == eb[-1]; ea--, eb--) {
  }
  la = int(ea - a);
  lb = int(eb - b);
  // If the sum of lengths exceeds what we can handle, return a lower bound.
  if (la + lb > 2 * kMaxColumnAlignSize)
    return std::min(abs(la - lb), threshold + 1);

  int *v = v_static + lb;
  v[1] = 0;
  for (int di = 0; di <= threshold; di++) {
    int low = -di + 2 * std::max(0, di - lb), high = di - 2 * std::max(0, di - la);
    for (int i = low; i <= high; i += 2) {
      int x = i == -di || (i != di && v[i - 1] < v[i + 1]) ? v[i + 1] : v[i - 1] + 1, y = x - i;
      while (x < la && y < lb && a[x] == b[y])
        x++, y++;
      v[i] = x;
      if (x == la && y == lb)
        return di;
    }
  }
  return threshold + 1;
}

int myersDiff(const std::string &a, const std::string &b, int threshold) {
  return myersDiff(a.data(), a.size(), b.data(), b.size(), threshold);
}

// Computes edit distance with O(N*M) Needleman-Wunsch algorithm
// and returns a distance vector where d[i] = cost of aligning a to b[0,i).
//
// Myers' diff algorithm is used to find best matching line while this one is
// used to align a single column because Myers' needs some twiddling to return
// distance vector.
std::vector<int> editDistanceVector(std::string a, std::string b) {
  std::vector<int> d(b.size() + 1);
  std::iota(d.begin(), d.end(), 0);
  for (int i = 0; i < (int)a.size(); i++) {
    int ul = d[0];
    d[0] = i + 1;
    for (int j = 0; j < (int)b.size(); j++) {
      int t = d[j + 1];
      d[j + 1] = a[i] == b[j] ? ul : std::min(d[j], d[j + 1]) + 1;
      ul = t;
    }
  }
  return d;
}

// Find matching position of |a[column]| in |b|.
// This is actually a single step of Hirschberg's sequence alignment algorithm.
int alignColumn(const std::string &a, int column, std::string b, bool is_end) {
  int head = 0, tail = 0;
  while (head < (int)a.size() && head < (int)b.size() && a[head] == b[head])
    head++;
  while (tail < (int)a.size() && tail < (int)b.size() && a[a.size() - 1 - tail] == b[b.size() - 1 - tail])
    tail++;
  if (column < head)
    return column;
  if ((int)a.size() - tail < column)
    return column + (int)b.size() - (int)a.size();
  if (std::max(a.size(), b.size()) - head - tail >= kMaxColumnAlignSize)
    return std::min(column, (int)b.size());

  // b[head, b.size() - tail)
  b = b.substr(head, b.size() - tail - head);

  // left[i] = cost of aligning a[head, column) to b[head, head + i)
  std::vector<int> left = editDistanceVector(a.substr(head, column - head), b);

  // right[i] = cost of aligning a[column, a.size() - tail) to b[head + i,
  // b.size() - tail)
  std::string a_rev = a.substr(column, a.size() - tail - column);
  std::reverse(a_rev.begin(), a_rev.end());
  std::reverse(b.begin(), b.end());
  std::vector<int> right = editDistanceVector(a_rev, b);
  std::reverse(right.begin(), right.end());

  int best = 0, best_cost = INT_MAX;
  for (size_t i = 0; i < left.size(); i++) {
    int cost = left[i] + right[i];
    if (is_end ? cost < best_cost : cost <= best_cost) {
      best_cost = cost;
      best = i;
    }
  }
  return head + best;
}

// Find matching buffer line of index_lines[line].
// By symmetry, this can also be used to find matching index line of a buffer
// line.
std::optional<int> findMatchingLine(const std::vector<std::string> &index_lines,
                                    const std::vector<int> &index_to_buffer, int line, int *column,
                                    const std::vector<std::string> &buffer_lines, bool is_end) {
  // If this is a confident mapping, returns.
  if (index_to_buffer[line] >= 0) {
    int ret = index_to_buffer[line];
    if (column)
      *column = alignColumn(index_lines[line], *column, buffer_lines[ret], is_end);
    return ret;
  }

  // Find the nearest two confident lines above and below.
  int up = line, down = line;
  while (--up >= 0 && index_to_buffer[up] < 0) {
  }
  while (++down < int(index_to_buffer.size()) && index_to_buffer[down] < 0) {
  }
  up = up < 0 ? 0 : index_to_buffer[up];
  down = down >= int(index_to_buffer.size()) ? int(buffer_lines.size()) - 1 : index_to_buffer[down];
  if (up > down)
    return std::nullopt;

  // Search for lines [up,down] and use Myers's diff algorithm to find the best
  // match (least edit distance).
  int best = up, best_dist = kMaxDiff + 1;
  const std::string &needle = index_lines[line];
  for (int i = up; i <= down; i++) {
    int dist = myersDiff(needle, buffer_lines[i], kMaxDiff);
    if (dist < best_dist) {
      best_dist = dist;
      best = i;
    }
  }
  if (column)
    *column = alignColumn(index_lines[line], *column, buffer_lines[best], is_end);
  return best;
}

} // namespace

WorkingFile::WorkingFile(const std::string &filename, const std::string &buffer_content)
    : filename(filename), buffer_content(buffer_content) {
  onBufferContentUpdated();

  // setIndexContent gets called when the file is opened.
}

void WorkingFile::setIndexContent(const std::string &index_content) {
  index_lines = toLines(index_content);
  same_lines = index_lines == buffer_lines;

  index_to_buffer.clear();
  buffer_to_index.clear();
}

void WorkingFile::onBufferContentUpdated() {
  buffer_lines = toLines(buffer_content);
  same_lines = index_lines == buffer_lines;

  index_to_buffer.clear();
  buffer_to_index.clear();
}

// Variant of Paul Heckel's diff algorithm to compute |index_to_buffer| and
// |buffer_to_index|.
// The core idea is that if a line is unique in both index and buffer,
// we are confident that the line appeared in index maps to the one appeared in
// buffer. And then using them as start points to extend upwards and downwards
// to align other identical lines (but not unique).
void WorkingFile::computeLineMapping() {
  std::unordered_map<uint64_t, int> hash_to_unique;
  std::vector<uint64_t> index_hashes(index_lines.size());
  std::vector<uint64_t> buffer_hashes(buffer_lines.size());
  index_to_buffer.resize(index_lines.size());
  buffer_to_index.resize(buffer_lines.size());
  hash_to_unique.reserve(std::max(index_to_buffer.size(), buffer_to_index.size()));

  // For index line i, set index_to_buffer[i] to -1 if line i is duplicated.
  int i = 0;
  for (StringRef line : index_lines) {
    uint64_t h = hashUsr(line);
    auto it = hash_to_unique.find(h);
    if (it == hash_to_unique.end()) {
      hash_to_unique[h] = i;
      index_to_buffer[i] = i;
    } else {
      if (it->second >= 0)
        index_to_buffer[it->second] = -1;
      index_to_buffer[i] = it->second = -1;
    }
    index_hashes[i++] = h;
  }

  // For buffer line i, set buffer_to_index[i] to -1 if line i is duplicated.
  i = 0;
  hash_to_unique.clear();
  for (StringRef line : buffer_lines) {
    uint64_t h = hashUsr(line);
    auto it = hash_to_unique.find(h);
    if (it == hash_to_unique.end()) {
      hash_to_unique[h] = i;
      buffer_to_index[i] = i;
    } else {
      if (it->second >= 0)
        buffer_to_index[it->second] = -1;
      buffer_to_index[i] = it->second = -1;
    }
    buffer_hashes[i++] = h;
  }

  // If index line i is the identical to buffer line j, and they are both
  // unique, align them by pointing from_index[i] to j.
  i = 0;
  for (auto h : index_hashes) {
    if (index_to_buffer[i] >= 0) {
      auto it = hash_to_unique.find(h);
      if (it != hash_to_unique.end() && it->second >= 0 && buffer_to_index[it->second] >= 0)
        index_to_buffer[i] = it->second;
      else
        index_to_buffer[i] = -1;
    }
    i++;
  }

  // Starting at unique lines, extend upwards and downwards.
  for (i = 0; i < (int)index_hashes.size() - 1; i++) {
    int j = index_to_buffer[i];
    if (0 <= j && j + 1 < buffer_hashes.size() && index_hashes[i + 1] == buffer_hashes[j + 1])
      index_to_buffer[i + 1] = j + 1;
  }
  for (i = (int)index_hashes.size(); --i > 0;) {
    int j = index_to_buffer[i];
    if (0 < j && index_hashes[i - 1] == buffer_hashes[j - 1])
      index_to_buffer[i - 1] = j - 1;
  }

  // |buffer_to_index| is a inverse mapping of |index_to_buffer|.
  std::fill(buffer_to_index.begin(), buffer_to_index.end(), -1);
  for (i = 0; i < (int)index_hashes.size(); i++)
    if (index_to_buffer[i] >= 0)
      buffer_to_index[index_to_buffer[i]] = i;
}

std::optional<int> WorkingFile::getBufferPosFromIndexPos(int line, int *column, bool is_end) {
  if (line == (int)index_lines.size() && (!column || !*column))
    return (int)buffer_lines.size();
  if (line < 0 || line >= (int)index_lines.size()) {
    LOG_S(WARNING) << "bad index_line (got " << line << ", expected [0, " << index_lines.size() << ")) in " << filename;
    return std::nullopt;
  }

  if (same_lines)
    return line;
  if (index_to_buffer.empty())
    computeLineMapping();
  return findMatchingLine(index_lines, index_to_buffer, line, column, buffer_lines, is_end);
}

std::optional<int> WorkingFile::getIndexPosFromBufferPos(int line, int *column, bool is_end) {
  if (line < 0 || line >= (int)buffer_lines.size())
    return std::nullopt;

  if (same_lines)
    return line;
  if (buffer_to_index.empty())
    computeLineMapping();
  return findMatchingLine(buffer_lines, buffer_to_index, line, column, index_lines, is_end);
}

Position WorkingFile::getCompletionPosition(Position pos, std::string *filter) const {
  int start = getOffsetForPosition(pos, buffer_content);
  int i = start;
  while (i > 0 && isAsciiIdentifierContinue(buffer_content[i - 1]))
    --i;
  *filter = buffer_content.substr(i, start - i);
  return getPositionForOffset(buffer_content, i);
}

WorkingFile *WorkingFiles::getFile(const std::string &path) {
  std::lock_guard lock(mutex);
  return getFileUnlocked(path);
}

WorkingFile *WorkingFiles::getFileUnlocked(const std::string &path) {
  auto it = files.find(path);
  return it != files.end() ? it->second.get() : nullptr;
}

std::string WorkingFiles::getContent(const std::string &path) {
  std::lock_guard lock(mutex);
  auto it = files.find(path);
  return it != files.end() ? it->second->buffer_content : "";
}

bool WorkingFile::hasIndexedLine(int line) {
  if (line < 0 || size_t(line) >= buffer_lines.size())
    return false;
  if (same_lines)
    return true;
  if (index_lines.empty())
    return false;
  if (buffer_to_index.empty())
    computeLineMapping();
  int mapped = buffer_to_index[line];
  return mapped >= 0 && buffer_lines[line] == index_lines[mapped];
}

const PreviewToken *WorkingFile::previewLocal(Position pos) {
  if (preview && !hasIndexedLine(pos.line))
    if (const auto *token = preview->at(pos); token && token->declaration >= 0)
      return token;
  return nullptr;
}

// Call from the event loop with mutex held. A different open buffer can
// change a declaration imported by the active document.
void WorkingFiles::invalidateProjectPreviews(bool header) {
  ++projectRevision;
  if (header) ++completionInputsRevision;
  for (auto &[path, wf] : files) {
    wf->headerInputsChanged |= header;
    wf->scalarPreview.reset();
    if (wf->preview && wf->preview->projectRevision)
      wf->preview = wf->localPreview;
  }
}

WorkingFile *WorkingFiles::onOpen(const TextDocumentItem &open) {
  std::lock_guard lock(mutex);

  std::string path = open.uri.getPath();
  std::string content = open.text;

  if (g_config->index.staged) {
    auto *previous = getFileUnlocked(path);
    auto disk = sharedFileContent(path);
    if ((previous && previous->buffer_content != content) || !disk || *disk != content)
      invalidateProjectPreviews(lookupExtension(path).second);
  }
  if (!g_config->index.staged && lookupExtension(path).second) ++completionInputsRevision;
  auto &wf = files[path];
  if (wf) {
    wf->buffer_content = content;
    wf->onBufferContentUpdated();
  } else {
    wf = std::make_unique<WorkingFile>(path, content);
  }
  wf->version = open.version;
  wf->revision = ++nextRevision;
  wf->preview.reset();
  wf->localPreview.reset();
  wf->lineComments.clear();
  if (g_config->index.staged)
    for (auto &[name, other] : files)
      if (other.get() != wf.get() && lookupExtension(name).second) {
        auto bytes = sharedFileContent(name);
        if (!bytes || *bytes != other->buffer_content) wf->headerInputsChanged = true;
      }
  return wf.get();
}

// Editing ordinary comment text cannot change the preprocessor token stream.
struct CommentChange {
  size_t offset;
  int64_t delta;
};

static std::optional<CommentChange> commentEdit(std::vector<std::pair<unsigned, unsigned>> &comments,
                                                llvm::StringRef oldText, llvm::StringRef newText) {
  size_t start = 0;
  while (start < oldText.size() && start < newText.size() && oldText[start] == newText[start]) ++start;
  if (start == oldText.size() && start == newText.size()) return CommentChange{start, 0};
  size_t oldEnd = oldText.size(), newEnd = newText.size();
  while (oldEnd > start && newEnd > start && oldText[oldEnd-1] == newText[newEnd-1]) { --oldEnd; --newEnd; }
  for (auto [begin, end] : comments) {
    if (start <= begin + 2 || start > end || oldEnd > end) continue;
    // Keep newlines, line splices, trigraphs and extension comment delimiters
    // out of the replacement, including combinations across its boundaries.
    auto slice = newText.slice(start, newEnd);
    if (slice.find_first_not_of(" ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.,-_") !=
        llvm::StringRef::npos)
      return {};
    const auto delta = int64_t(newText.size()) - int64_t(oldText.size());
    for (auto &span : comments) {
      if (span.first > start) span.first = static_cast<unsigned>(span.first + delta);
      if (span.second >= start) span.second = static_cast<unsigned>(span.second + delta);
    }
    return CommentChange{start, delta};
  }
  return {};
}

// All expansions of this header macro were observed by the project compiler.
// Replay only when a single replacement keyword changed and every expansion
// was a direct builtin conversion. Any other input change expires the trace.
static bool replayScalarEdit(ScalarAnalysis &facts, const std::string &path, llvm::StringRef before,
                             llvm::StringRef after, bool &unchanged) {
  for (const auto &macro : facts.macros) {
    if (lowerPathIfInsensitive(macro.file) != lowerPathIfInsensitive(path) ||
        macro.offset > before.size() || macro.offset > after.size() ||
        !before.substr(macro.offset).starts_with(macro.replacement) ||
        before.take_front(macro.offset) != after.take_front(macro.offset))
      continue;
    auto suffix = before.drop_front(macro.offset + macro.replacement.size());
    auto word = after.drop_front(macro.offset);
    if (!word.consume_back(suffix) || word.empty())
      continue;
    if (word != "bool" && word != "char" && word != "short" && word != "int" && word != "long" &&
        word != "float" && word != "double")
      continue;
    unchanged = macro.declarations.empty();
    const unsigned changedOffset = macro.offset;
    const auto oldLength = macro.replacement.size();
    for (auto &proof : facts.macros) {
      if (lowerPathIfInsensitive(proof.file) != lowerPathIfInsensitive(path)) continue;
      if (proof.offset == changedOffset) {
        proof.replacement = word.str();
        for (auto site : proof.declarations) {
          auto &type = facts.types.at(site);
          type = (llvm::StringRef(type).starts_with("const ") ? "const " : "") + word.str();
        }
      } else if (proof.offset > changedOffset)
        proof.offset = static_cast<unsigned>(proof.offset - oldLength + word.size());
    }
    return true;
  }
  return false;
}
void WorkingFiles::onChange(const TextDocumentDidChangeParam &change) {
  std::lock_guard lock(mutex);

  std::string path = change.textDocument.uri.getPath();
  WorkingFile *file = getFileUnlocked(path);
  if (!file) {
    LOG_S(WARNING) << "Could not change " << path << " because it was not open";
    return;
  }

  file->timestamp =
      chrono::duration_cast<chrono::seconds>(chrono::high_resolution_clock::now().time_since_epoch()).count();

  const bool header = lookupExtension(path).second;
  std::string previous;
  if (g_config->index.staged && header)
    previous = file->buffer_content;
  file->revision = ++nextRevision;
  file->preview.reset();
  file->localPreview.reset();

  // version: number | null
  if (change.textDocument.version)
    file->version = *change.textDocument.version;

  for (const TextDocumentContentChangeEvent &diff : change.contentChanges) {
    // Per the spec replace everything if the rangeLength and range are not set.
    // See https://github.com/Microsoft/language-server-protocol/issues/9.
    if (!diff.range) {
      file->buffer_content = diff.text;
      file->onBufferContentUpdated();
    } else {
      int start_offset = getOffsetForPosition(diff.range->start, file->buffer_content);
      // Ignore TextDocumentContentChangeEvent.rangeLength which causes trouble
      // when UTF-16 surrogate pairs are used.
      int end_offset = getOffsetForPosition(diff.range->end, file->buffer_content);
      file->buffer_content.replace(file->buffer_content.begin() + start_offset,
                                   file->buffer_content.begin() + end_offset, diff.text);
      file->onBufferContentUpdated();
    }
  }
  if (header) ++completionInputsRevision;
  if (g_config->index.staged) {
    auto trivia = header ? commentEdit(file->lineComments, previous, file->buffer_content) : std::nullopt;
    if (!trivia) file->lineComments.clear();
    auto oldGeneration = projectRevision++;
    for (auto &[name, open] : files) {
      bool otherHeader = header && open.get() != file;
      bool unchanged = otherHeader && trivia.has_value();
      auto &scalar = open->scalarPreview;
      if (otherHeader && scalar && scalar->projectRevision == oldGeneration) {
        if (trivia) {
          for (auto &proof : scalar->scalars.macros)
            if (proof.offset > trivia->offset && lowerPathIfInsensitive(proof.file) == lowerPathIfInsensitive(path))
              proof.offset = static_cast<unsigned>(proof.offset + trivia->delta);
          scalar->projectRevision = projectRevision;
        } else if (replayScalarEdit(scalar->scalars, path, previous, file->buffer_content, unchanged)) {
          scalar->projectRevision = projectRevision;
        }
      }
      if (scalar && scalar->projectRevision == projectRevision)
        open->scalarAttempt = projectRevision;
      else
        scalar.reset();
      if (open->preview && open->preview->projectRevision) {
        if (unchanged && open->preview->projectRevision == oldGeneration)
          open->preview->projectRevision = projectRevision;
        else
          open->preview = open->localPreview;
      }
      if (open->cursorHovers) {
        if (unchanged && open->cursorHovers->projectRevision == oldGeneration)
          open->cursorHovers->projectRevision = projectRevision;
        else
          open->cursorHovers.reset();
      }
      open->headerInputsChanged |= header && !unchanged;
    }
  }
}

void WorkingFiles::onClose(const std::string &path, bool discard) {
  std::lock_guard lock(mutex);
  files.erase(path);
  if (!g_config->index.staged && lookupExtension(path).second) ++completionInputsRevision;
  if (discard && g_config->index.staged)
    invalidateProjectPreviews(lookupExtension(path).second);
}

// LSP character offsets are UTF-16 code units; the compiler's are UTF-8 bytes.
int getOffsetForPosition(Position pos, std::string_view content) {
  size_t i = 0;
  while (pos.line > 0 && i < content.size())
    if (content[i++] == '\n') --pos.line;
  while (pos.character > 0 && i < content.size() && content[i] != '\n') {
    unsigned char c = content[i];
    int width = c >= 0xf0 ? 2 : 1;
    if (pos.character < width) break;
    pos.character -= width;
    ++i;
    while (i < content.size() && (static_cast<unsigned char>(content[i]) & 0xc0) == 0x80) ++i;
  }
  return int(i);
}

std::string_view lexIdentifierAroundPos(Position position, std::string_view content) {
  int start = getOffsetForPosition(position, content), end = start + 1;
  char c;

  // We search for :: before the cursor but not after to get the qualifier.
  for (; start > 0; start--) {
    c = content[start - 1];
    if (c == ':' && start > 1 && content[start - 2] == ':')
      start--;
    else if (!isAsciiIdentifierContinue(c))
      break;
  }
  for (; end < content.size() && isAsciiIdentifierContinue(content[end]); end++)
    ;

  return content.substr(start, end - start);
}
} // namespace ccls
