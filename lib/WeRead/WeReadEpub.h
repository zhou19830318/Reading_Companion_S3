/* Adapted from the CrossMux WeRead client via the OnePage WeRead port.
MIT License

Copyright (c) 2025 Dave Allie
Copyright (c) 2026 FreeInk
Copyright (c) 2026 EEGO A4 Template Firmware contributors
Copyright (c) 2025 CrossPoint Reader organization

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
*/
#pragma once

#include <string>
#include <vector>

struct WeReadEpubChapter {
  std::string title;
  std::string path;
  std::string chapterUid;
  // `chapterInfos[].tar`: per-chapter resource archive. The decoded XHTML often
  // points its <img> at `res.weread.qq.com/wrepub/<entry>` (no extension), and
  // the same <entry> lives inside this archive as a raw JPEG/PNG. Empty when
  // the catalog has no artwork for the chapter.
  std::string imageArchive;
};

struct WeReadEpubImage {
  std::string name;
  std::string path;
  std::string mediaType;
  bool cover = false;
};

// Each chapter path points to a complete UTF-8 XHTML document. The output is a
// store-only EPUB 3 archive (no compression), built next to the destination and
// renamed into place only after the central directory is complete.
bool writeWeReadEpub(const std::string& destination, const std::string& bookId, const std::string& title,
                     const std::vector<WeReadEpubChapter>& chapters, const std::vector<WeReadEpubImage>& images = {});
