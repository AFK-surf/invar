// Platform-independent helpers for Windows Toast COM CustomActivator:
//   - Deterministic per-AUMID RFC 4122 UUID v5 (SHA-256 derived) CLSID generation
//   - Structured <toast launch="..."> payload encode/decode with XML escaping and 2048-char bound
//   - Thread-safe (pid_token, seq) activation deduplicator that always passes cross-restart Action Center toasts
//   - Quoted LocalServer32 command line builder
//
// Included by win_notify.cpp on Windows and compiled standalone on macOS/Linux/Windows for unit tests.
// Written in exception-free C++14/C++17 with no Windows headers and no min/max macro hazards.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_set>

namespace mb {

// Windows Toast XML `launch` attribute maximum length (UTF-16 code units).
static const size_t kMaxToastLaunchChars = 2048;

struct ToastGuid {
  uint32_t data1;
  uint16_t data2;
  uint16_t data3;
  uint8_t data4[8];
};

inline bool operator==(const ToastGuid &a, const ToastGuid &b) {
  return a.data1 == b.data1 && a.data2 == b.data2 && a.data3 == b.data3 &&
         std::memcmp(a.data4, b.data4, sizeof(a.data4)) == 0;
}

inline bool operator!=(const ToastGuid &a, const ToastGuid &b) { return !(a == b); }

namespace detail {

// Minimal self-contained FIPS 180-4 SHA-256 (zero external dependencies).
class Sha256 {
 public:
  Sha256() { reset(); }

  void reset() {
    state_[0] = 0x6a09e667u;
    state_[1] = 0xbb67ae85u;
    state_[2] = 0x3c6ef372u;
    state_[3] = 0xa54ff53au;
    state_[4] = 0x510e527fu;
    state_[5] = 0x9b05688cu;
    state_[6] = 0x1f83d9abu;
    state_[7] = 0x5be0cd19u;
    bit_len_ = 0;
    buf_len_ = 0;
  }

  void update(const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
      buf_[buf_len_++] = data[i];
      if (buf_len_ == 64) {
        transform(buf_);
        bit_len_ += 512;
        buf_len_ = 0;
      }
    }
  }

  void update_str(const char *s, size_t len) {
    update(reinterpret_cast<const uint8_t *>(s), len);
  }

  void finish(uint8_t out[32]) {
    uint64_t total_bits = bit_len_ + static_cast<uint64_t>(buf_len_) * 8u;
    buf_[buf_len_++] = 0x80u;
    if (buf_len_ > 56) {
      while (buf_len_ < 64) buf_[buf_len_++] = 0;
      transform(buf_);
      buf_len_ = 0;
    }
    while (buf_len_ < 56) buf_[buf_len_++] = 0;
    for (int i = 7; i >= 0; --i) {
      buf_[buf_len_++] = static_cast<uint8_t>((total_bits >> (i * 8)) & 0xFFu);
    }
    transform(buf_);
    for (int i = 0; i < 8; ++i) {
      out[i * 4 + 0] = static_cast<uint8_t>((state_[i] >> 24) & 0xFFu);
      out[i * 4 + 1] = static_cast<uint8_t>((state_[i] >> 16) & 0xFFu);
      out[i * 4 + 2] = static_cast<uint8_t>((state_[i] >> 8) & 0xFFu);
      out[i * 4 + 3] = static_cast<uint8_t>(state_[i] & 0xFFu);
    }
  }

 private:
  static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

  void transform(const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(block[i * 4 + 0]) << 24) | (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(block[i * 4 + 2]) << 8) | static_cast<uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t temp1 = h + s1 + ch + k[i] + w[i];
      uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t temp2 = s0 + maj;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
  }

  uint32_t state_[8];
  uint64_t bit_len_;
  uint8_t buf_[64];
  size_t buf_len_;
};

inline void append_utf8_cp(std::string &out, uint32_t cp) {
  if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) cp = 0xFFFDu;
  if (cp <= 0x7Fu) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFu) {
    out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0xFFFFu) {
    out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else {
    out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  }
}

inline void append_wide_cp(std::wstring &out, uint32_t cp) {
  if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) cp = 0xFFFDu;
#if defined(_WIN32) || (defined(__WCHAR_MAX__) && __WCHAR_MAX__ <= 0xFFFF)
  if (cp <= 0xFFFFu) {
    out.push_back(static_cast<wchar_t>(cp));
  } else {
    uint32_t u = cp - 0x10000u;
    out.push_back(static_cast<wchar_t>(0xD800u + (u >> 10)));
    out.push_back(static_cast<wchar_t>(0xDC00u + (u & 0x3FFu)));
  }
#else
  out.push_back(static_cast<wchar_t>(cp));
#endif
}

inline std::string wide_to_utf8(const std::wstring &w) {
  std::string out;
  out.reserve(w.size());
  for (size_t i = 0; i < w.size(); ++i) {
    uint32_t c = static_cast<uint32_t>(w[i]);
#if defined(_WIN32) || (defined(__WCHAR_MAX__) && __WCHAR_MAX__ <= 0xFFFF)
    if (c >= 0xD800u && c <= 0xDBFFu && i + 1 < w.size()) {
      uint32_t lo = static_cast<uint32_t>(w[i + 1]);
      if (lo >= 0xDC00u && lo <= 0xDFFFu) {
        c = 0x10000u + (((c - 0xD800u) << 10) | (lo - 0xDC00u));
        ++i;
      }
    }
#endif
    append_utf8_cp(out, c);
  }
  return out;
}

inline std::wstring utf8_to_wide(const std::string &s) {
  std::wstring out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    uint8_t b0 = static_cast<uint8_t>(s[i]);
    uint32_t cp = 0xFFFDu;
    if (b0 < 0x80u) {
      cp = b0;
      i += 1;
    } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < s.size()) {
      uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
      if ((b1 & 0xC0u) == 0x80u) {
        uint32_t v = ((static_cast<uint32_t>(b0 & 0x1Fu) << 6) | static_cast<uint32_t>(b1 & 0x3Fu));
        if (v >= 0x80u) cp = v;
        i += 2;
      } else {
        i += 1;
      }
    } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < s.size()) {
      uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
      uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
      if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
        uint32_t v = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) | (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
                     static_cast<uint32_t>(b2 & 0x3Fu);
        if (v >= 0x800u && (v < 0xD800u || v > 0xDFFFu)) cp = v;
        i += 3;
      } else {
        i += 1;
      }
    } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < s.size()) {
      uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
      uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
      uint8_t b3 = static_cast<uint8_t>(s[i + 3]);
      if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
        uint32_t v = (static_cast<uint32_t>(b0 & 0x07u) << 18) | (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
                     (static_cast<uint32_t>(b2 & 0x3Fu) << 6) | static_cast<uint32_t>(b3 & 0x3Fu);
        if (v >= 0x10000u && v <= 0x10FFFFu) cp = v;
        i += 4;
      } else {
        i += 1;
      }
    } else {
      i += 1;
    }
    append_wide_cp(out, cp);
  }
  return out;
}

inline bool is_unreserved_byte(uint8_t b) {
  return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9') || b == '-' || b == '_' ||
         b == '.' || b == '~';
}

inline wchar_t hex_digit_lower(unsigned v) {
  return static_cast<wchar_t>(v < 10 ? (L'0' + v) : (L'a' + (v - 10)));
}

inline wchar_t hex_digit_upper(unsigned v) {
  return static_cast<wchar_t>(v < 10 ? (L'0' + v) : (L'A' + (v - 10)));
}

inline int from_hex(wchar_t c) {
  if (c >= L'0' && c <= L'9') return static_cast<int>(c - L'0');
  if (c >= L'a' && c <= L'f') return static_cast<int>(c - L'a' + 10);
  if (c >= L'A' && c <= L'F') return static_cast<int>(c - L'A' + 10);
  return -1;
}

inline void append_hex_u64(std::wstring &out, uint64_t v) {
  if (v == 0) {
    out.push_back(L'0');
    return;
  }
  wchar_t tmp[16];
  size_t n = 0;
  while (v > 0 && n < 16) {
    tmp[n++] = hex_digit_lower(static_cast<unsigned>(v & 0xFu));
    v >>= 4;
  }
  while (n > 0) out.push_back(tmp[--n]);
}

inline bool parse_hex_u64(const std::wstring &s, uint64_t &out) {
  if (s.empty() || s.size() > 16) return false;
  uint64_t v = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    int d = from_hex(s[i]);
    if (d < 0) return false;
    v = (v << 4) | static_cast<uint64_t>(d);
  }
  out = v;
  return true;
}

// Percent-encodes `w` as UTF-8 into ASCII wide chars, stopping cleanly on a Unicode scalar value boundary so the
// appended length never exceeds `max_chars`.
inline void append_pct_bounded(std::wstring &out, const std::wstring &w, size_t max_chars) {
  size_t used = 0;
  for (size_t i = 0; i < w.size(); ++i) {
    uint32_t cp = static_cast<uint32_t>(w[i]);
#if defined(_WIN32) || (defined(__WCHAR_MAX__) && __WCHAR_MAX__ <= 0xFFFF)
    if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < w.size()) {
      uint32_t lo = static_cast<uint32_t>(w[i + 1]);
      if (lo >= 0xDC00u && lo <= 0xDFFFu) {
        cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
        ++i;
      }
    }
#endif
    std::string u8;
    append_utf8_cp(u8, cp);
    size_t need = 0;
    for (size_t j = 0; j < u8.size(); ++j) {
      need += is_unreserved_byte(static_cast<uint8_t>(u8[j])) ? 1u : 3u;
    }
    if (used + need > max_chars) break;
    for (size_t j = 0; j < u8.size(); ++j) {
      uint8_t b = static_cast<uint8_t>(u8[j]);
      if (is_unreserved_byte(b)) {
        out.push_back(static_cast<wchar_t>(b));
      } else {
        out.push_back(L'%');
        out.push_back(hex_digit_upper((b >> 4) & 0xFu));
        out.push_back(hex_digit_upper(b & 0xFu));
      }
    }
    used += need;
  }
}

inline std::wstring decode_pct(const std::wstring &in) {
  std::string bytes;
  bytes.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    wchar_t c = in[i];
    if (c == L'%' && i + 2 < in.size()) {
      int hi = from_hex(in[i + 1]);
      int lo = from_hex(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        bytes.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    if (c < 0x80) {
      bytes.push_back(static_cast<char>(c));
    } else {
      uint32_t cp = static_cast<uint32_t>(c);
#if defined(_WIN32) || (defined(__WCHAR_MAX__) && __WCHAR_MAX__ <= 0xFFFF)
      if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < in.size()) {
        uint32_t lo = static_cast<uint32_t>(in[i + 1]);
        if (lo >= 0xDC00u && lo <= 0xDFFFu) {
          cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
          ++i;
        }
      }
#endif
      append_utf8_cp(bytes, cp);
    }
  }
  return utf8_to_wide(bytes);
}

}  // namespace detail

// Derives a deterministic RFC 4122 UUID v5 (SHA-256 derived) CLSID from an arbitrary UTF-8 AUMID.
inline ToastGuid clsid_for_aumid_utf8(const std::string &aumid_utf8) {
  // Fixed generic namespace seed (16 bytes) for per-AUMID COM CustomActivator derivation.
  static const uint8_t kNamespace[16] = {
      0x9b, 0x7c, 0x3e, 0x21, 0x8a, 0x4f, 0x4d, 0x16, 0x92, 0xc4, 0x6e, 0x51, 0x0a, 0x83, 0xf7, 0x3b,
  };
  static const char kDomainTag[] = "invar-win-toast-activator-v1:";

  detail::Sha256 sha;
  sha.update(kNamespace, sizeof(kNamespace));
  sha.update_str(kDomainTag, sizeof(kDomainTag) - 1);
  if (!aumid_utf8.empty()) {
    sha.update_str(aumid_utf8.data(), aumid_utf8.size());
  }
  uint8_t digest[32];
  sha.finish(digest);

  ToastGuid g{};
  g.data1 = (static_cast<uint32_t>(digest[0]) << 24) | (static_cast<uint32_t>(digest[1]) << 16) |
            (static_cast<uint32_t>(digest[2]) << 8) | static_cast<uint32_t>(digest[3]);
  g.data2 = static_cast<uint16_t>((static_cast<uint16_t>(digest[4]) << 8) | static_cast<uint16_t>(digest[5]));
  uint16_t raw3 = static_cast<uint16_t>((static_cast<uint16_t>(digest[6]) << 8) | static_cast<uint16_t>(digest[7]));
  g.data3 = static_cast<uint16_t>((raw3 & 0x0FFFu) | 0x5000u);  // RFC 4122 version 5
  g.data4[0] = static_cast<uint8_t>((digest[8] & 0x3Fu) | 0x80u);  // RFC 4122 variant (10xx)
  for (int i = 1; i < 8; ++i) g.data4[i] = digest[8 + i];
  return g;
}

inline ToastGuid clsid_for_aumid(const std::wstring &aumid) {
  return clsid_for_aumid_utf8(detail::wide_to_utf8(aumid));
}

// Formats a ToastGuid as `{xxxxxxxx-xxxx-5xxx-yxxx-xxxxxxxxxxxx}` (38 wide characters, lowercase hex).
inline std::wstring format_toast_guid(const ToastGuid &g) {
  std::wstring out;
  out.reserve(38);
  out.push_back(L'{');
  for (int i = 7; i >= 0; --i) out.push_back(detail::hex_digit_lower((g.data1 >> (i * 4)) & 0xFu));
  out.push_back(L'-');
  for (int i = 3; i >= 0; --i) out.push_back(detail::hex_digit_lower((g.data2 >> (i * 4)) & 0xFu));
  out.push_back(L'-');
  for (int i = 3; i >= 0; --i) out.push_back(detail::hex_digit_lower((g.data3 >> (i * 4)) & 0xFu));
  out.push_back(L'-');
  for (int i = 0; i < 2; ++i) {
    out.push_back(detail::hex_digit_lower((g.data4[i] >> 4) & 0xFu));
    out.push_back(detail::hex_digit_lower(g.data4[i] & 0xFu));
  }
  out.push_back(L'-');
  for (int i = 2; i < 8; ++i) {
    out.push_back(detail::hex_digit_lower((g.data4[i] >> 4) & 0xFu));
    out.push_back(detail::hex_digit_lower(g.data4[i] & 0xFu));
  }
  out.push_back(L'}');
  return out;
}

// Escapes XML text content (keeps \n and \t, strips illegal XML 1.0 control characters).
inline std::wstring xml_escape_text(const std::wstring &s) {
  std::wstring out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    wchar_t c = s[i];
    switch (c) {
      case L'&': out += L"&amp;"; break;
      case L'<': out += L"&lt;"; break;
      case L'>': out += L"&gt;"; break;
      case L'"': out += L"&quot;"; break;
      case L'\'': out += L"&apos;"; break;
      default:
        if ((c >= 0x20 || c == L'\n' || c == L'\t') && static_cast<uint32_t>(c) != 0xFFFEu &&
            static_cast<uint32_t>(c) != 0xFFFFu) {
          out.push_back(c);
        }
        break;
    }
  }
  return out;
}

// Escapes XML attribute values (escapes & < > " ' and strips control characters < 0x20).
inline std::wstring xml_escape_attr(const std::wstring &s) {
  std::wstring out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    wchar_t c = s[i];
    switch (c) {
      case L'&': out += L"&amp;"; break;
      case L'<': out += L"&lt;"; break;
      case L'>': out += L"&gt;"; break;
      case L'"': out += L"&quot;"; break;
      case L'\'': out += L"&apos;"; break;
      default:
        if (c >= 0x20 && static_cast<uint32_t>(c) != 0xFFFEu && static_cast<uint32_t>(c) != 0xFFFFu) {
          out.push_back(c);
        }
        break;
    }
  }
  return out;
}

// Encodes (pid_token, seq, tag, opens) into a self-contained pure-ASCII `launch` payload strictly bounded to
// `max_chars` (default 2048) UTF-16 code units. `opens` is encoded first so it is preserved intact whenever it fits,
// and any truncation occurs strictly on a complete Unicode scalar value boundary so decoding is always lossless for
// the retained prefix and XML is always valid.
inline std::wstring encode_toast_launch(uint64_t pid_token, uint64_t seq, const std::wstring &tag,
                                        const std::wstring &opens, size_t max_chars = kMaxToastLaunchChars) {
  std::wstring out;
  out.reserve(max_chars < 256 ? max_chars : 256);
  out += L"v1;p=";
  detail::append_hex_u64(out, pid_token);
  out += L";s=";
  detail::append_hex_u64(out, seq);
  out += L";o=";

  // Reserve 3 characters for ";t=" so the tag field always exists in the structured payload.
  const size_t kTagSepLen = 3;
  if (out.size() + kTagSepLen >= max_chars) {
    return out.size() <= max_chars ? out : out.substr(0, max_chars);
  }
  size_t opens_budget = max_chars - out.size() - kTagSepLen;
  detail::append_pct_bounded(out, opens, opens_budget);
  out += L";t=";
  size_t tag_budget = out.size() < max_chars ? (max_chars - out.size()) : 0;
  detail::append_pct_bounded(out, tag, tag_budget);
  return out;
}

// Decodes `invoked_args` produced by `encode_toast_launch`, with graceful fallback for empty or bare strings.
// Always succeeds so clicking any notification (even empty or legacy `invokedArgs`) still wakes the main window.
inline bool parse_toast_launch(const std::wstring &invoked_args, std::wstring &out_tag, std::wstring &out_opens,
                               uint64_t &out_pid_token, uint64_t &out_seq) {
  out_tag.clear();
  out_opens.clear();
  out_pid_token = 0;
  out_seq = 0;
  if (invoked_args.empty()) return true;
  if (invoked_args.size() < 3 || invoked_args[0] != L'v' || invoked_args[1] != L'1' || invoked_args[2] != L';') {
    out_opens = invoked_args;
    return true;
  }

  size_t pos = 3;
  while (pos <= invoked_args.size()) {
    size_t semi = invoked_args.find(L';', pos);
    std::wstring part = (semi == std::wstring::npos) ? invoked_args.substr(pos) : invoked_args.substr(pos, semi - pos);
    size_t eq = part.find(L'=');
    if (eq != std::wstring::npos && eq > 0) {
      std::wstring key = part.substr(0, eq);
      std::wstring val = part.substr(eq + 1);
      if (key == L"p") {
        uint64_t parsed = 0;
        if (detail::parse_hex_u64(val, parsed)) out_pid_token = parsed;
      } else if (key == L"s") {
        uint64_t parsed = 0;
        if (detail::parse_hex_u64(val, parsed)) out_seq = parsed;
      } else if (key == L"o") {
        out_opens = detail::decode_pct(val);
      } else if (key == L"t") {
        out_tag = detail::decode_pct(val);
      }
    }
    if (semi == std::wstring::npos) break;
    pos = semi + 1;
  }
  return true;
}

// Convenience overload when only (tag, opens, seq) are needed.
inline bool parse_toast_launch(const std::wstring &invoked_args, std::wstring &out_tag, std::wstring &out_opens,
                               uint64_t &out_seq) {
  uint64_t pid_token = 0;
  return parse_toast_launch(invoked_args, out_tag, out_opens, pid_token, out_seq);
}

// Builds a well-formed ToastGeneric XML document with optional escaped `launch` attribute.
inline std::wstring build_toast_xml(const std::wstring &title, const std::wstring &body,
                                    const std::wstring &launch = std::wstring(), bool silent = false) {
  std::wstring xml;
  if (launch.empty()) {
    xml = L"<toast>";
  } else {
    xml = L"<toast launch=\"" + xml_escape_attr(launch) + L"\">";
  }
  xml += L"<visual><binding template=\"ToastGeneric\"><text>" + xml_escape_text(title) + L"</text><text>" +
         xml_escape_text(body) + L"</text></binding></visual>";
  if (silent) xml += L"<audio silent=\"true\"/>";
  xml += L"</toast>";
  return xml;
}

// Deduplicates duplicate activation callbacks for the same in-process toast (e.g. if both COM CustomActivator and
// fallback add_Activated ever fire for the same (pid_token, seq)). Notifications from a previous process run
// (different pid_token) or without a seq (seq == 0 / Action Center legacy) are always allowed through.
class ToastActivationDedup {
 public:
  static const size_t kDefaultCapacity = 256;

  explicit ToastActivationDedup(uint64_t current_pid_token = 0, size_t capacity = kDefaultCapacity)
      : current_pid_token_(current_pid_token), capacity_(capacity > 0 ? capacity : 1) {}

  void set_current_pid_token(uint64_t token) {
    std::lock_guard<std::mutex> lock(mu_);
    if (current_pid_token_ != token) {
      current_pid_token_ = token;
      order_.clear();
      seen_.clear();
    }
  }

  bool should_dispatch(uint64_t pid_token, uint64_t seq) {
    if (pid_token == 0 || seq == 0) return true;
    std::lock_guard<std::mutex> lock(mu_);
    if (current_pid_token_ == 0 || pid_token != current_pid_token_) return true;
    if (seen_.find(seq) != seen_.end()) return false;
    if (order_.size() >= capacity_) {
      uint64_t oldest = order_.front();
      order_.pop_front();
      seen_.erase(oldest);
    }
    order_.push_back(seq);
    seen_.insert(seq);
    return true;
  }

 private:
  std::mutex mu_;
  uint64_t current_pid_token_;
  size_t capacity_;
  std::deque<uint64_t> order_;
  std::unordered_set<uint64_t> seen_;
};

// Builds a properly quoted Windows COM LocalServer32 command line: `"<exe_path>" <arg>`.
// Follows Windows CommandLineToArgvW quoting rules for backslashes and embedded quotes.
inline std::wstring build_local_server_command(const std::wstring &exe_path,
                                               const std::wstring &arg = L"--mb-toast-activated") {
  if (exe_path.empty()) return std::wstring();
  std::wstring trimmed = exe_path;
  if (trimmed.size() >= 2 && trimmed.front() == L'"' && trimmed.back() == L'"') {
    trimmed = trimmed.substr(1, trimmed.size() - 2);
  }
  if (trimmed.empty()) return std::wstring();

  std::wstring out;
  out.reserve(trimmed.size() + arg.size() + 8);
  out.push_back(L'"');
  size_t bs = 0;
  for (size_t i = 0; i < trimmed.size(); ++i) {
    wchar_t c = trimmed[i];
    if (c == L'\\') {
      ++bs;
    } else if (c == L'"') {
      // Double preceding backslashes and escape the embedded quote.
      out.append(bs * 2 + 1, L'\\');
      out.push_back(L'"');
      bs = 0;
    } else {
      if (bs > 0) {
        out.append(bs, L'\\');
        bs = 0;
      }
      out.push_back(c);
    }
  }
  // Double any trailing backslashes so they do not escape the closing quote.
  if (bs > 0) out.append(bs * 2, L'\\');
  out.push_back(L'"');
  if (!arg.empty()) {
    out.push_back(L' ');
    out += arg;
  }
  return out;
}

}  // namespace mb
