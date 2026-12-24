#include "LocalBooks.h"

#include <BookMatch.h>
#include <FsHelpers.h>
#include <HalStorage.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "RecentBooksStore.h"

namespace LocalBooks {
namespace {

std::string baseNameOf(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool isBookFile(const std::string& path) {
  return FsHelpers::hasEpubExtension(path) || FsHelpers::hasXtcExtension(path) || FsHelpers::hasTxtExtension(path) ||
         FsHelpers::hasMarkdownExtension(path);
}

std::string titleOf(const RecentBook& book) { return book.title.empty() ? stemOf(book.path) : book.title; }

int rankFile(const std::u32string& q, const std::string& path) {
  return std::min(BookMatch::rank(q, BookMatch::normalize(stemOf(path))),
                  BookMatch::rank(q, BookMatch::normalize(baseNameOf(path))));
}

}  // namespace

std::string stemOf(const std::string& path) {
  const std::string name = baseNameOf(path);
  const size_t dot = name.find_last_of('.');
  return dot == std::string::npos ? name : name.substr(0, dot);
}

void forEach(const std::function<bool(const std::string& path)>& visit) {
  struct ScanDir {
    std::string path;
    int depth;
  };
  // Limits bound the time the main loop is blocked. Only book files count
  // towards the book limit, so fonts or music can no longer crowd books out.
  constexpr size_t kMaxBooks = 1000;
  constexpr size_t kMaxEntries = 4000;
  constexpr size_t kMaxDirs = 64;
  constexpr int kMaxDepth = 4;
  std::vector<ScanDir> dirs;
  dirs.push_back({"/", 0});
  size_t books = 0;
  size_t entries = 0;
  while (!dirs.empty()) {
    const ScanDir current = dirs.back();
    dirs.pop_back();
    auto dir = Storage.open(current.path.c_str());
    if (!dir || !dir.isDirectory()) continue;
    dir.rewindDirectory();
    char name[256];
    while (books < kMaxBooks && entries < kMaxEntries) {
      auto entry = dir.openNextFile();
      if (!entry) break;
      ++entries;
      if (entry.getName(name, sizeof(name)) == 0 || name[0] == '.') continue;
      std::string child = current.path;
      if (child.back() != '/') child += '/';
      child += name;
      if (entry.isDirectory()) {
        if (current.depth < kMaxDepth && dirs.size() < kMaxDirs) dirs.push_back({std::move(child), current.depth + 1});
        continue;
      }
      if (!isBookFile(child)) continue;
      ++books;
      if (!visit(child)) return;
    }
  }
}

bool resolve(const char* query, Resolved& out) {
  out = Resolved{};
  if (query == nullptr || query[0] == '\0') return false;
  const auto& recents = RECENT_BOOKS.getBooks();

  const bool wantRecent = std::strcmp(query, "@recent") == 0;
  const bool wantPrevious = std::strcmp(query, "@previous") == 0;
  if (wantRecent || wantPrevious) {
    int skip = wantPrevious ? 1 : 0;
    for (const RecentBook& book : recents) {
      if (book.path.empty() || !Storage.exists(book.path.c_str())) continue;
      if (skip-- > 0) continue;
      out = {book.path, titleOf(book)};
      return true;
    }
    return false;
  }

  if (query[0] == '/') {
    const std::string path = query;
    if (!isBookFile(path) || path.find("/.") != std::string::npos || !Storage.exists(query)) return false;
    out = {path, stemOf(path)};
    for (const RecentBook& book : recents) {
      if (book.path == path) out.title = titleOf(book);
    }
    return true;
  }

  const std::u32string q = BookMatch::normalize(query);
  if (q.empty()) return false;
  int best = BookMatch::kNoMatch;
  // Recent books carry parsed metadata titles; they win ties.
  for (const RecentBook& book : recents) {
    if (book.path.empty() || !Storage.exists(book.path.c_str())) continue;
    const int r = std::min(BookMatch::rank(q, BookMatch::normalize(book.title)), rankFile(q, book.path));
    if (r < best) {
      best = r;
      out = {book.path, titleOf(book)};
    }
  }
  if (best == 0) return true;

  // A weak hit among recent books must not hide a better file on the card.
  forEach([&](const std::string& path) {
    const int r = rankFile(q, path);
    if (r < best) {
      best = r;
      out = {path, stemOf(path)};
    }
    return best != 0;
  });
  return best != BookMatch::kNoMatch;
}

}  // namespace LocalBooks
