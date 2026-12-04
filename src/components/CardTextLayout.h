#pragma once

#include <GfxRenderer.h>

#include <cstdint>
#include <string>
#include <vector>

// Display layout for the relay's word/dictionary cards.
//
// The card is prose with 【section】 markers and often several numbered senses
// on one line ("1. 放弃，抛弃 2. 放纵，任凭"). Drawing the relay text verbatim
// leaves markers and closing punctuation stranded at the start/end of wrapped
// lines, which reads badly on the 480px screen. This helper normalises the
// card once and both the word card and the review card render the same way:
//
//   【释义】               ← label, drawn bold by the caller
//   1. 放弃，抛弃
//   2. 放纵，任凭
//   3. （指船只等）失事沉没
//
// Wrapping stays local to cards; the reader's justified layout is untouched.
namespace CardTextLayout {

inline constexpr int MAX_LINES = 32;

inline bool isSpace(const char c) { return c == ' ' || c == '\t'; }
inline bool isDigit(const char c) { return c >= '0' && c <= '9'; }
// A 3-byte UTF-8 lead byte is a CJK character in the scripts this card uses.
inline bool isCjkLead(const unsigned char c) { return c >= 0xE0; }

inline size_t charLen(const std::string& text, const size_t at) {
  const unsigned char c = static_cast<unsigned char>(text[at]);
  if (c < 0x80) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 1;
}

inline uint32_t decode(const std::string& text, const size_t at) {
  const unsigned char c = static_cast<unsigned char>(text[at]);
  if (c < 0x80) return c;
  if ((c & 0xE0) == 0xC0 && at + 1 < text.size()) {
    return ((c & 0x1F) << 6) | (static_cast<unsigned char>(text[at + 1]) & 0x3F);
  }
  if ((c & 0xF0) == 0xE0 && at + 2 < text.size()) {
    return ((c & 0x0F) << 12) | ((static_cast<unsigned char>(text[at + 1]) & 0x3F) << 6) |
           (static_cast<unsigned char>(text[at + 2]) & 0x3F);
  }
  if ((c & 0xF8) == 0xF0 && at + 3 < text.size()) {
    return ((c & 0x07) << 18) | ((static_cast<unsigned char>(text[at + 1]) & 0x3F) << 12) |
           ((static_cast<unsigned char>(text[at + 2]) & 0x3F) << 6) | (static_cast<unsigned char>(text[at + 3]) & 0x3F);
  }
  return c;
}

// Punctuation that must not start a line (it hangs past the right margin
// instead, the usual CJK typesetting rule).
inline bool isClosingPunct(const uint32_t cp) {
  switch (cp) {
    case 0x3002:  // 。
    case 0xFF0C:  // ，
    case 0x3001:  // 、
    case 0xFF1B:  // ；
    case 0xFF1A:  // ：
    case 0xFF01:  // ！
    case 0xFF1F:  // ？
    case 0xFF09:  // ）
    case 0x300B:  // 》
    case 0x300D:  // 」
    case 0x300F:  // 』
    case 0x3011:  // 】
    case 0x2026:  // …
    case 0x201D:  // ”
    case 0x2019:  // ’
      return true;
    default:
      return false;
  }
}

// Punctuation that must not end a line.
inline bool isOpeningPunct(const uint32_t cp) {
  switch (cp) {
    case 0xFF08:  // （
    case 0x300A:  // 《
    case 0x300C:  // 「
    case 0x300E:  // 『
    case 0x3010:  // 【
    case 0x201C:  // “
    case 0x2018:  // ‘
      return true;
    default:
      return false;
  }
}

inline std::string trim(std::string text) {
  size_t begin = 0;
  while (begin < text.size() && isSpace(text[begin])) ++begin;
  size_t end = text.size();
  while (end > begin && isSpace(text[end - 1])) --end;
  return text.substr(begin, end - begin);
}

inline size_t lastCharStart(const std::string& text) {
  if (text.empty()) return 0;
  size_t at = text.size() - 1;
  while (at > 0 && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) --at;
  return at;
}

// Split numbered senses at their markers so each starts on its own line. A
// marker is 1-2 digits plus '.' / ')' / '、' / '）', preceded by whitespace and
// followed by whitespace or a CJK character. Decimals ("2.5") and years stay
// intact.
inline std::vector<std::string> splitNumbered(const std::string& text) {
  std::vector<std::string> parts;
  size_t start = 0;
  for (size_t i = 1; i < text.size(); ++i) {
    if (!isDigit(text[i]) || !isSpace(text[i - 1])) continue;

    size_t j = i;
    while (j < text.size() && isDigit(text[j]) && j - i < 3) ++j;
    const size_t digits = j - i;
    if (digits == 0 || digits > 2 || j >= text.size()) continue;

    size_t markerEnd = j;
    bool marker = false;
    if (text[j] == '.' || text[j] == ')') {
      // Keep "2.5" as one token.
      if (!(text[j] == '.' && j + 1 < text.size() && isDigit(text[j + 1]))) {
        markerEnd = j + 1;
        marker = true;
      }
    } else if (text.compare(j, 3, "\xE3\x80\x81") == 0) {  // 、
      markerEnd = j + 3;
      marker = true;
    } else if (text.compare(j, 3, "\xEF\xBC\x89") == 0) {  // ）
      markerEnd = j + 3;
      marker = true;
    }
    if (!marker) continue;
    if (markerEnd < text.size() && !isSpace(text[markerEnd]) &&
        !isCjkLead(static_cast<unsigned char>(text[markerEnd]))) {
      continue;
    }

    std::string previous = trim(text.substr(start, i - 1 - start));
    if (!previous.empty()) parts.push_back(std::move(previous));
    start = i;
    i = markerEnd - 1;
  }

  std::string tail = trim(text.substr(start));
  if (!tail.empty()) parts.push_back(std::move(tail));
  return parts;
}

// Undo the two wrap artifacts that make a card look broken: a lone closing
// mark on its own line, and an opening mark dangling at the right edge.
inline void fixPunctuation(std::vector<std::string>& lines) {
  for (size_t i = 1; i < lines.size();) {
    if (lines[i].empty()) {
      lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(i));
      continue;
    }
    const size_t len = charLen(lines[i], 0);
    if (isClosingPunct(decode(lines[i], 0))) {
      lines[i - 1] += lines[i].substr(0, len);
      lines[i].erase(0, len);
      lines[i] = trim(std::move(lines[i]));
      if (lines[i].empty()) {
        lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(i));
        continue;
      }
    }
    ++i;
  }
  for (size_t i = 0; i + 1 < lines.size(); ++i) {
    while (!lines[i].empty()) {
      const size_t at = lastCharStart(lines[i]);
      if (!isOpeningPunct(decode(lines[i], at))) break;
      lines[i + 1] = lines[i].substr(at) + lines[i + 1];
      lines[i].erase(at);
      lines[i] = trim(std::move(lines[i]));
    }
  }
}

// Wrap one card line into display lines with the numbered-sense and punctuation
// rules above. `fontId` carries the IPA face for 【音标】 content.
inline std::vector<std::string> wrap(GfxRenderer& renderer, const int fontId, const std::string& text,
                                     const int maxWidth) {
  std::vector<std::string> lines;
  if (text.empty() || maxWidth <= 0) return lines;
  for (const auto& part : splitNumbered(text)) {
    auto wrapped = renderer.wrappedText(fontId, part.c_str(), maxWidth, MAX_LINES);
    for (auto& line : wrapped) {
      std::string trimmed = trim(std::move(line));
      if (!trimmed.empty()) lines.push_back(std::move(trimmed));
    }
  }
  fixPunctuation(lines);
  return lines;
}

// Split "【音标】 abc" into the label (including the brackets) and its payload.
inline bool parseLabel(const std::string& line, std::string& label, std::string& rest) {
  if (line.rfind("\xE3\x80\x90", 0) != 0) return false;  // 【
  const size_t end = line.find("\xE3\x80\x91");          // 】
  if (end == std::string::npos) return false;
  label = line.substr(0, end + 3);
  size_t begin = end + 3;
  while (begin < line.size() && isSpace(line[begin])) ++begin;
  rest = line.substr(begin);
  return true;
}

}  // namespace CardTextLayout
