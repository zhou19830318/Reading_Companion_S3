#pragma once

#include <cstdint>

// Radio Browser station directory (https://www.radio-browser.info).
//
// The catalog is a plain JSON API with free community mirrors. Stations are
// copied into fixed-size records: the whole JSON body is parsed and dropped, and
// nothing here allocates while the list is displayed.
namespace Radio {

struct Station {
  char name[48];
  char url[192];
  char country[3];
};

// Top-level download cap: 24 stations of the requested filter is ~30 KB of JSON.
// A mirror that answers with more than this is not the directory we asked for.
static constexpr int MAX_STATIONS = 24;

// Fetch up to `max` (<= MAX_STATIONS) MP3 stations, most-clicked first.
// `countryCode` is a two-letter code ("CN"), or nullptr/"" for worldwide.
// Returns the number of stations written to `out`, or -1 when every mirror
// failed (offline, TLS error, or a body that is not the expected JSON).
//
// A successful fetch is cached under /.crosspoint/radio_<cc|world>.bin and
// reused for CACHE_TTL_SECONDS. The directory call costs 3-13 s on the device
// (TLS + 27 KB body), which is the whole reason the cache exists; a stale or
// unreadable cache simply falls through to the network.
int fetchStations(Station* out, int max, const char* countryCode);

// Keyword search in the same region (a station name or a frequency: "97.4").
// Unlike fetchStations this never touches the cache: the query is user-typed and
// a stale result would be misleading. Same return contract.
int searchStations(Station* out, int max, const char* query, const char* countryCode);

// Click counts move on the order of days, so a day-old list is as good as a new
// one and far cheaper.
static constexpr uint32_t CACHE_TTL_SECONDS = 24 * 60 * 60;

}  // namespace Radio
