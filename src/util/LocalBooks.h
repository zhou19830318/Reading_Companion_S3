#pragma once

#include <functional>
#include <string>

// Books on the SD card: enumeration and spoken-query resolution.
namespace LocalBooks {

struct Resolved {
  std::string path;
  std::string title;
};

std::string stemOf(const std::string& path);

// Depth-bounded walk over book files (hidden entries skipped). visit() returns false to stop.
void forEach(const std::function<bool(const std::string& path)>& visit);

// query: "@recent", "@previous", an absolute book path (from the relay's copy of
// the catalog) or a title / file-name fragment.
bool resolve(const char* query, Resolved& out);

}  // namespace LocalBooks
