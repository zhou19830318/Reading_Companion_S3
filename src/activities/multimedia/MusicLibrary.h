#pragma once

#include <string>
#include <vector>

#include "activities/multimedia/MediaItem.h"

// Shared /music playlist scanner used by both MultimediaActivity and the
// digital-twin media.play precheck. The list is sorted by path and capped at
// kMaxTracks, matching what MultimediaActivity shows on screen.
namespace MusicLibrary {

constexpr int kMaxTracks = 128;

// Clears `tracks` and fills it with up to kMaxTracks absolute /music/*.mp3
// paths in sorted order.
void loadTracks(std::vector<std::string>& tracks);

// Basename without the .mp3 extension, used as the on-screen/voice title.
std::string stemOf(const std::string& path);

// Builds the MediaPlayerActivity playlist for the scanned paths.
std::vector<MediaItem> buildPlaylist(const std::vector<std::string>& tracks);

}  // namespace MusicLibrary
