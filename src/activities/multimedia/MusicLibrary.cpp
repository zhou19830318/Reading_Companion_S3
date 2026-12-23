#include "activities/multimedia/MusicLibrary.h"

#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cctype>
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
  auto normalize = [](const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
      const unsigned char c = static_cast<unsigned char>(text[i]);
      // Drop the possessive particle "的" (E7 9A 84), matching ActivityManager.
      if (c == 0xE7 && i + 2 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0x9A &&
          static_cast<unsigned char>(text[i + 2]) == 0x84) {
        i += 3;
        continue;
      }
      if (c >= 0x80) {
        out.push_back(static_cast<char>(c));
      } else if (std::isalnum(c) != 0) {
        out.push_back(static_cast<char>(std::tolower(c)));
      }
      ++i;
    }
    return out;
  };
  auto score = [](const std::string& q, const std::string& candidate) {
    if (q.empty() || candidate.empty()) return 99;
    if (candidate == q) return 0;
    if (candidate.rfind(q, 0) == 0) return 1;
    if (candidate.find(q) != std::string::npos) return 2;
    if (q.find(candidate) != std::string::npos) return 3;
    size_t qi = 0;
    for (const char c : candidate) {
      if (qi < q.size() && c == q[qi]) ++qi;
    }
    return qi == q.size() ? 4 : 99;
  };
  const std::string q = normalize(query);
  if (q.empty()) return -1;
  int bestIndex = -1;
  int bestScore = 99;
  for (size_t i = 0; i < tracks.size(); ++i) {
    const std::string stem = normalize(stemOf(tracks[i]));
    const int s = score(q, stem);
    if (s < bestScore) {
      bestScore = s;
      bestIndex = static_cast<int>(i);
      if (s == 0) break;
    }
  }
  return bestIndex;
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
