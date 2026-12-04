#pragma once

#include <string>

// One playable entry handed to MediaPlayerActivity: a local file or a station
// URL. The player owns the whole list so previous/next works without reaching
// back into the screen that opened it.
struct MediaItem {
  std::string title;
  std::string source;  // absolute SD path or http(s) URL
  bool stream = false;
};
