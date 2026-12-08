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

// Saved favourites are small and read on every visit, so a fixed table keeps
// the whole feature allocation-free.
static constexpr int MAX_FAVORITES = 16;

// Each candidate costs one HTTP(S) handshake to verify, so a first scan probes
// at most this many of the most-clicked stations. The verified result is cached,
// making later visits instant.
static constexpr int MAX_SCAN_CANDIDATES = 12;

// Per-station probe timeout. Long enough for a slow public stream to answer its
// headers, short enough that a dead host does not stall the scan for a minute.
static constexpr uint32_t PROBE_TIMEOUT_MS = 2200;

// Fetch up to `max` (<= MAX_STATIONS) MP3 stations, most-clicked first, then
// probe each stream and keep only the ones that answer with a playable
// response. `countryCode` is a two-letter code ("CN"), or nullptr/"" for
// worldwide. `onProgress(done, total)` is called while probing so the UI can
// paint a progress popup; it may be null.
// Returns the number of playable stations written to `out`, or -1 when every
// mirror failed (offline, TLS error, or a body that is not the expected JSON).
//
// The verified list is cached under /.crosspoint/radio_<cc|world>.bin and reused
// for CACHE_TTL_SECONDS. The directory call costs 3-13 s on the device (TLS +
// 27 KB body) and the probe pass costs a few seconds more, which is the whole
// reason the cache exists; a stale or unreadable cache falls through to the
// network. `ignoreCache` forces a fresh fetch and re-probe (the user-facing
// "rescan" action) and overwrites the cache on success.
int fetchStations(Station* out, int max, const char* countryCode, void (*onProgress)(int done, int total) = nullptr,
                  bool ignoreCache = false);

// Keyword search in the same region (a station name or a frequency: "97.4").
// Results are probed like fetchStations but never cached: the query is
// user-typed and a stale result would be misleading. Same return contract.
int searchStations(Station* out, int max, const char* query, const char* countryCode,
                   void (*onProgress)(int done, int total) = nullptr);

// Saved favourites live in /.crosspoint/radio_favs.bin. loadFavorites returns
// the count written to `out` (0 when the file is missing or unreadable), while
// saveFavorites replaces the file atomically enough for a power-loss-prone SD
// card: the record is small and only written on an explicit user action.
int loadFavorites(Station* out, int max);
bool saveFavorites(const Station* in, int count);

// Station URLs are the identity used by the favourite toggle; names can repeat
// across regions and duplicates would make removal ambiguous.
bool sameStation(const Station& a, const Station& b);

// Click counts move on the order of days, so a half-day-old verified list is as
// good as a new one and far cheaper.
static constexpr uint32_t CACHE_TTL_SECONDS = 12 * 60 * 60;

}  // namespace Radio
