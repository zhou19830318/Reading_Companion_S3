#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace DeviceTwin {
namespace detail {

// Bounded JSON writer shared by the protocol frame builders and the executor's
// UI/settings result builders. It never allocates and always NUL-terminates
// when cap > 0. Once the output would exceed cap, ok() becomes false and
// finish() returns 0 so callers can fail cleanly instead of sending truncated
// JSON.
class JsonWriter {
 public:
  JsonWriter(char* out, size_t cap) : out_(out), cap_(cap) {
    if (out_ != nullptr && cap_ > 0) out_[0] = '\0';
  }

  bool ok() const { return ok_; }
  size_t finish() const { return ok_ ? pos_ : 0; }
  size_t size() const { return pos_; }

  void raw(const char* s) {
    if (s == nullptr) return;
    write(s, std::strlen(s));
  }
  void ch(char c) {
    if (!ok_) return;
    if (pos_ + 1 >= cap_) {
      ok_ = false;
      return;
    }
    out_[pos_++] = c;
    out_[pos_] = '\0';
  }
  void key(const char* k) {
    quoted(k);
    ch(':');
  }
  void quoted(const char* s) {
    ch('"');
    if (s != nullptr) {
      for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p != '\0' && ok_; ++p) {
        const unsigned char c = *p;
        switch (c) {
          case '"':
            raw("\\\"");
            break;
          case '\\':
            raw("\\\\");
            break;
          case '\b':
            raw("\\b");
            break;
          case '\f':
            raw("\\f");
            break;
          case '\n':
            raw("\\n");
            break;
          case '\r':
            raw("\\r");
            break;
          case '\t':
            raw("\\t");
            break;
          default:
            if (c < 0x20) {
              char esc[7];
              std::snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned>(c));
              raw(esc);
            } else {
              ch(static_cast<char>(c));
            }
            break;
        }
      }
    }
    ch('"');
  }
  void num(int64_t v) {
    char tmp[32];
    std::snprintf(tmp, sizeof(tmp), "%lld", static_cast<long long>(v));
    raw(tmp);
  }
  void unum(uint64_t v) {
    char tmp[32];
    std::snprintf(tmp, sizeof(tmp), "%llu", static_cast<unsigned long long>(v));
    raw(tmp);
  }
  void boolean(bool v) { raw(v ? "true" : "false"); }
  void progress(double v) {
    if (!std::isfinite(v) || v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    char tmp[32];
    std::snprintf(tmp, sizeof(tmp), "%.6f", v);
    raw(tmp);
  }

 private:
  void write(const char* s, size_t n) {
    if (!ok_) return;
    if (pos_ + n >= cap_) {
      ok_ = false;
      return;
    }
    std::memcpy(out_ + pos_, s, n);
    pos_ += n;
    out_[pos_] = '\0';
  }

  char* out_;
  size_t cap_;
  size_t pos_ = 0;
  bool ok_ = true;
};

}  // namespace detail
}  // namespace DeviceTwin
