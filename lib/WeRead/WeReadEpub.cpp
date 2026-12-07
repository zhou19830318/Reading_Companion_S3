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
#include "WeReadEpub.h"

#include <HalStorage.h>
#include <Memory.h>
#include <esp_rom_crc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

uint32_t crc32Update(uint32_t crc, const uint8_t* data, size_t length) { return ~esp_rom_crc32_le(~crc, data, length); }

// Store-only ZIP writer. Chapters are already XHTML text and images are
// compressed formats, so deflating them would only cost CPU on the S3.
class StoreOnlyZipWriter {
 public:
  bool begin(const std::string& outputPath, const std::string& centralPath, uint8_t* buffer, const size_t bufferSize) {
    if (!buffer || bufferSize == 0) return false;
    outputPath_ = outputPath;
    centralPath_ = centralPath;
    if (Storage.exists(outputPath_.c_str())) Storage.remove(outputPath_.c_str());
    if (Storage.exists(centralPath_.c_str())) Storage.remove(centralPath_.c_str());
    if (!Storage.openFileForWrite("WR", outputPath_, output_) ||
        !Storage.openFileForWrite("WR", centralPath_, central_)) {
      return false;
    }
    buffer_ = buffer;
    bufferSize_ = bufferSize;
    entryCount_ = 0;
    active_ = true;
    return true;
  }

  bool addBuffer(const char* name, const uint8_t* data, const size_t len) {
    if (!active_ || !name || (!data && len != 0) || len > UINT32_MAX || output_.position() > UINT32_MAX) {
      return false;
    }
    CentralRecord record;
    if (strlen(name) >= sizeof(record.name)) return false;
    strcpy(record.name, name);
    record.crc = crc32Update(0xFFFFFFFF, data, len) ^ 0xFFFFFFFF;
    record.size = static_cast<uint32_t>(len);
    record.localOffset = static_cast<uint32_t>(output_.position());
    record.flags = 0x0800;  // UTF-8 names
    return writeLocalHeader(name, record.flags, record.crc, record.size) && writeBytes(output_, data, len) &&
           appendCentral(record);
  }

  bool addFile(const char* name, const std::string& sourcePath) {
    if (!active_ || !name || output_.position() > UINT32_MAX) return false;
    HalFile source;
    if (!Storage.openFileForRead("WR", sourcePath, source) || source.size() > UINT32_MAX) return false;

    CentralRecord record;
    if (strlen(name) >= sizeof(record.name)) return false;
    strcpy(record.name, name);
    record.size = static_cast<uint32_t>(source.size());
    record.localOffset = static_cast<uint32_t>(output_.position());
    record.flags = 0x0808;  // UTF-8 + data descriptor
    if (!writeLocalHeader(name, record.flags, 0, 0)) return false;

    uint32_t crc = 0xFFFFFFFF;
    uint32_t copied = 0;
    while (copied < record.size) {
      const size_t wanted = std::min<size_t>(bufferSize_, record.size - copied);
      const int got = source.read(buffer_, wanted);
      if (got <= 0 || !writeBytes(output_, buffer_, static_cast<size_t>(got))) return false;
      crc = crc32Update(crc, buffer_, static_cast<size_t>(got));
      copied += static_cast<uint32_t>(got);
      // 130+ images plus chapters can take far longer than the 5 s task
      // watchdog; without a yield the WeRead worker was aborted mid-assembly.
      vTaskDelay(1);
    }
    record.crc = crc ^ 0xFFFFFFFF;
    return writeU32(output_, 0x08074B50) && writeU32(output_, record.crc) && writeU32(output_, record.size) &&
           writeU32(output_, record.size) && appendCentral(record);
  }

  bool finish() {
    if (!active_) return false;
    central_.flush();
    central_.close();
    if (output_.position() > UINT32_MAX) return false;
    const uint32_t centralOffset = static_cast<uint32_t>(output_.position());
    bool centralOk = true;
    {
      HalFile centralRead;
      if (!Storage.openFileForRead("WR", centralPath_, centralRead)) {
        centralOk = false;
      }
      for (uint16_t i = 0; centralOk && i < entryCount_; ++i) {
        CentralRecord record;
        if (centralRead.read(&record, sizeof(record)) != static_cast<int>(sizeof(record)) ||
            !writeCentralHeader(record)) {
          centralOk = false;
        }
      }
    }
    if (!centralOk || output_.position() > UINT32_MAX) return false;
    const uint32_t centralSize = static_cast<uint32_t>(output_.position()) - centralOffset;
    const bool ok = writeU32(output_, 0x06054B50) && writeU16(output_, 0) && writeU16(output_, 0) &&
                    writeU16(output_, entryCount_) && writeU16(output_, entryCount_) &&
                    writeU32(output_, centralSize) && writeU32(output_, centralOffset) && writeU16(output_, 0);
    output_.flush();
    output_.close();
    active_ = false;
    buffer_ = nullptr;
    bufferSize_ = 0;
    Storage.remove(centralPath_.c_str());
    if (!ok) Storage.remove(outputPath_.c_str());
    return ok;
  }

  void abort() {
    if (output_.isOpen()) output_.close();
    if (central_.isOpen()) central_.close();
    buffer_ = nullptr;
    bufferSize_ = 0;
    active_ = false;
    entryCount_ = 0;
    if (!outputPath_.empty() && Storage.exists(outputPath_.c_str())) Storage.remove(outputPath_.c_str());
    if (!centralPath_.empty() && Storage.exists(centralPath_.c_str())) Storage.remove(centralPath_.c_str());
  }

 private:
  struct CentralRecord {
    char name[128] = {};
    uint32_t crc = 0;
    uint32_t size = 0;
    uint32_t localOffset = 0;
    uint16_t flags = 0;
  };

  bool writeBytes(HalFile& file, const void* data, const size_t len) {
    return len == 0 || file.write(data, len) == len;
  }

  bool writeU16(HalFile& file, const uint16_t value) {
    const uint8_t bytes[] = {static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8)};
    return writeBytes(file, bytes, sizeof(bytes));
  }

  bool writeU32(HalFile& file, const uint32_t value) {
    const uint8_t bytes[] = {static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8),
                             static_cast<uint8_t>(value >> 16), static_cast<uint8_t>(value >> 24)};
    return writeBytes(file, bytes, sizeof(bytes));
  }

  bool writeLocalHeader(const char* name, const uint16_t flags, const uint32_t crc, const uint32_t size) {
    const size_t nameLen = strlen(name);
    return nameLen < sizeof(CentralRecord{}.name) && writeU32(output_, 0x04034B50) && writeU16(output_, 20) &&
           writeU16(output_, flags) && writeU16(output_, 0) && writeU16(output_, 0) && writeU16(output_, 0) &&
           writeU32(output_, crc) && writeU32(output_, size) && writeU32(output_, size) &&
           writeU16(output_, static_cast<uint16_t>(nameLen)) && writeU16(output_, 0) &&
           writeBytes(output_, name, nameLen);
  }

  bool appendCentral(const CentralRecord& record) {
    if (entryCount_ == UINT16_MAX || central_.write(&record, sizeof(record)) != sizeof(record)) return false;
    ++entryCount_;
    return true;
  }

  bool writeCentralHeader(const CentralRecord& record) {
    const size_t nameLen = strlen(record.name);
    return writeU32(output_, 0x02014B50) && writeU16(output_, 20) && writeU16(output_, 20) &&
           writeU16(output_, record.flags) && writeU16(output_, 0) && writeU16(output_, 0) && writeU16(output_, 0) &&
           writeU32(output_, record.crc) && writeU32(output_, record.size) && writeU32(output_, record.size) &&
           writeU16(output_, static_cast<uint16_t>(nameLen)) && writeU16(output_, 0) && writeU16(output_, 0) &&
           writeU16(output_, 0) && writeU16(output_, 0) && writeU32(output_, 0) &&
           writeU32(output_, record.localOffset) && writeBytes(output_, record.name, nameLen);
  }

  HalFile output_;
  HalFile central_;
  uint8_t* buffer_ = nullptr;
  size_t bufferSize_ = 0;
  std::string outputPath_;
  std::string centralPath_;
  uint16_t entryCount_ = 0;
  bool active_ = false;
};

std::string xmlEscape(const std::string& text) {
  std::string xml;
  xml.reserve(text.size() + 16);
  for (const char ch : text) {
    switch (ch) {
      case '&':
        xml += "&amp;";
        break;
      case '<':
        xml += "&lt;";
        break;
      case '>':
        xml += "&gt;";
        break;
      default:
        xml += ch;
        break;
    }
  }
  return xml;
}

}  // namespace

bool writeWeReadEpub(const std::string& destination, const std::string& bookId, const std::string& title,
                     const std::vector<WeReadEpubChapter>& chapters, const std::vector<WeReadEpubImage>& images) {
  if (chapters.empty() || Storage.exists(destination.c_str())) return false;
  const auto temporary = destination + ".part";

  auto buffer = makeUniqueNoThrow<uint8_t[]>(16 * 1024);
  if (!buffer) return false;
  StoreOnlyZipWriter zip;
  if (!zip.begin(temporary, temporary + ".central", buffer.get(), 16 * 1024)) return false;

  const auto add = [&zip](const char* path, const std::string& data) {
    return zip.addBuffer(path, reinterpret_cast<const uint8_t*>(data.data()), data.size());
  };

  std::string manifest = R"(<item id="nav" href="nav.xhtml" media-type="application/xhtml+xml" properties="nav"/>)";
  std::string spine;
  std::string navigation;
  bool ok =
      add("mimetype", "application/epub+zip") &&
      add("META-INF/container.xml",
          R"(<?xml version="1.0" encoding="UTF-8"?><container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="EPUB/book.opf" media-type="application/oebps-package+xml"/></rootfiles></container>)");
  for (size_t index = 0; ok && index < chapters.size(); ++index) {
    const auto id = "chapter" + std::to_string(index + 1);
    const auto name = "weread-" + chapters[index].chapterUid + ".xhtml";
    ok = zip.addFile(("EPUB/" + name).c_str(), chapters[index].path);
    manifest += "<item id=\"" + id + "\" href=\"" + name + "\" media-type=\"application/xhtml+xml\"/>";
    spine += "<itemref idref=\"" + id + "\"/>";
    navigation += "<li><a href=\"" + name + "\">" + xmlEscape(chapters[index].title) + "</a></li>";
  }
  for (size_t index = 0; ok && index < images.size(); ++index) {
    const auto& image = images[index];
    ok = zip.addFile(("EPUB/" + image.name).c_str(), image.path);
    manifest += "<item id=\"image" + std::to_string(index) + "\" href=\"" + image.name + "\" media-type=\"" +
                image.mediaType + "\"" + (image.cover ? " properties=\"cover-image\"" : "") + "/>";
  }
  const auto opf =
      R"(<?xml version="1.0" encoding="UTF-8"?><package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="book"><metadata xmlns:dc="http://purl.org/dc/elements/1.1/"><dc:identifier id="book">urn:weread:)" +
      xmlEscape(bookId) + "</dc:identifier><dc:title>" + xmlEscape(title) +
      R"(</dc:title><dc:language>zh</dc:language><meta property="dcterms:modified">2026-01-01T00:00:00Z</meta></metadata><manifest>)" +
      manifest + "</manifest><spine>" + spine + "</spine></package>";
  const auto nav =
      R"(<?xml version="1.0" encoding="UTF-8"?><html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops"><head><title>目录</title></head><body><nav epub:type="toc"><ol>)" +
      navigation + "</ol></nav></body></html>";
  if (!ok || !add("EPUB/book.opf", opf) || !add("EPUB/nav.xhtml", nav) || !zip.finish()) {
    zip.abort();
    return false;
  }
  if (!Storage.rename(temporary.c_str(), destination.c_str())) {
    Storage.remove(temporary.c_str());
    return false;
  }
  return true;
}
