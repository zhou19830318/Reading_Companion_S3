#pragma once

#include <cstddef>
#include <string>
#include <string_view>

// Title matching for spoken "open ..." requests. Pure C++ so host tests cover it.
namespace BookMatch {

constexpr int kNoMatch = 1 << 30;

// UTF-8 -> comparable code points: ASCII and full-width letters/digits are
// lowercased; punctuation (ASCII, CJK, full-width), emoji/symbols and the
// particle "的" are dropped. Matching on code points (not bytes) avoids false
// subsequence hits.
inline std::u32string normalize(std::string_view text) {
  std::u32string out;
  out.reserve(text.size());
  size_t i = 0;
  while (i < text.size()) {
    const auto lead = static_cast<unsigned char>(text[i]);
    const size_t len = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 0;
    if (len == 0 || i + len > text.size()) {
      ++i;  // invalid or truncated byte
      continue;
    }
    char32_t cp = len == 1 ? lead : lead & (0x7F >> len);
    for (size_t k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
    i += len;

    if (cp >= 0xFF10 && cp <= 0xFF19) cp = U'0' + (cp - 0xFF10);
    if (cp >= 0xFF21 && cp <= 0xFF3A) cp = U'a' + (cp - 0xFF21);
    if (cp >= 0xFF41 && cp <= 0xFF5A) cp = U'a' + (cp - 0xFF41);

    if (cp < 0x80) {
      if (cp >= U'A' && cp <= U'Z') cp += 32;
      if (!((cp >= U'a' && cp <= U'z') || (cp >= U'0' && cp <= U'9'))) continue;
    } else if ((cp >= 0x00A0 && cp <= 0x00BF) || (cp >= 0x2000 && cp <= 0x206F) || (cp >= 0x2190 && cp <= 0x21FF) ||
               (cp >= 0x2300 && cp <= 0x23FF) || (cp >= 0x2600 && cp <= 0x27BF) || (cp >= 0x2B00 && cp <= 0x2BFF) ||
               (cp >= 0x3000 && cp <= 0x303F) || (cp >= 0xFE00 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF65) ||
               (cp >= 0x1F000 && cp <= 0x1FAFF) || cp == 0x7684) {
      continue;
    }
    out.push_back(cp);
  }
  return out;
}

// Lower is better; 0 is exact; kNoMatch means unrelated. Within a tier the
// candidate whose length is closest to the query wins.
inline int rank(const std::u32string& query, const std::u32string& candidate) {
  if (query.empty() || candidate.empty()) return kNoMatch;
  if (query == candidate) return 0;
  const size_t diff =
      query.size() > candidate.size() ? query.size() - candidate.size() : candidate.size() - query.size();
  const int penalty = static_cast<int>(diff < 999 ? diff : 999);
  if (candidate.compare(0, query.size(), query) == 0) return 1000 + penalty;
  if (candidate.find(query) != std::u32string::npos) return 2000 + penalty;
  // "余华的活着" contains the title "活着"; a one-character title is too weak.
  if (candidate.size() >= 2 && query.find(candidate) != std::u32string::npos) return 3000 + penalty;
  if (query.size() >= 3 && candidate.size() <= query.size() * 3) {
    size_t qi = 0;
    for (const char32_t c : candidate) {
      if (qi < query.size() && c == query[qi]) ++qi;
    }
    if (qi == query.size()) return 4000 + penalty;
  }
  return kNoMatch;
}

}  // namespace BookMatch
