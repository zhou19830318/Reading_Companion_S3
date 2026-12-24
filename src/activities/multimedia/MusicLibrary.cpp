#include "activities/multimedia/MusicLibrary.h"

#include <BookMatch.h>
#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace MusicLibrary {
namespace {

constexpr const char* kMusicDir = "/music";
constexpr size_t kNameBufferSize = 128;

bool hasMp3Extension(const char* name) {
  const size_t len = std::strlen(name);
  if (len < 4) return false;
  const char* ext = name + len - 4;
  return ext[0] == '.' && (ext[1] == 'm' || ext[1] == 'M') && (ext[2] == 'p' || ext[2] == 'P') && (ext[3] == '3');
}

}  // namespace

void loadTracks(std::vector<std::string>& tracks) {
  tracks.clear();

  auto dir = Storage.open(kMusicDir);
  if (!dir || !dir.isDirectory()) {
    LOG_INF("MM", "no %s directory", kMusicDir);
    return;
  }
  dir.rewindDirectory();

  char name[kNameBufferSize];
  // Reserve the ceiling: push_back growth would copy every path three times.
  tracks.reserve(kMaxTracks);
  for (auto file = dir.openNextFile(); file && static_cast<int>(tracks.size()) < kMaxTracks;
       file = dir.openNextFile()) {
    if (file.isDirectory()) {
      continue;
    }
    const size_t nameLen = file.getName(name, sizeof(name));
    if (nameLen == 0 || name[0] == '.' || !hasMp3Extension(name)) {
      continue;
    }
    std::string path = kMusicDir;
    path += '/';
    path += name;
    tracks.push_back(std::move(path));
  }
  dir.close();

  std::sort(tracks.begin(), tracks.end());
  LOG_INF("MM", "%u tracks in %s", static_cast<unsigned>(tracks.size()), kMusicDir);
}

std::string stemOf(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
  const size_t dot = name.find_last_of('.');
  return dot == std::string::npos ? name : name.substr(0, dot);
}

int findTrackIndex(const std::vector<std::string>& tracks, const std::string& query) {
  // Same code-point normalisation as book matching: drops punctuation/emoji/
  // "的", folds width/case, so "邓紫棋的泡沫😔" matches "G.E.M. 邓紫棋 - 泡沫".
  const std::u32string q = BookMatch::normalize(query);
  if (q.empty()) return -1;
  int bestIndex = -1;
  int bestScore = BookMatch::kNoMatch;
  for (size_t i = 0; i < tracks.size(); ++i) {
    const int s = BookMatch::rank(q, BookMatch::normalize(stemOf(tracks[i])));
    if (s < bestScore) {
      bestScore = s;
      bestIndex = static_cast<int>(i);
      if (s == 0) break;
    }
  }
  return bestScore == BookMatch::kNoMatch ? -1 : bestIndex;
}

std::vector<MediaItem> buildPlaylist(const std::vector<std::string>& tracks) {
  std::vector<MediaItem> playlist;
  playlist.reserve(tracks.size());
  for (const std::string& path : tracks) {
    playlist.push_back({stemOf(path), path, /*stream=*/false});
  }
  return playlist;
}

}  // namespace MusicLibrary
