#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace replayarena::json {

// Minimal JSON helpers for backend adapters (issue #24).
//
// Scope is exactly what an HTTP adapter needs and nothing more: emitting a
// string literal into a hand-built request body, and extracting one
// top-level string field from a response object. A JSON library dependency
// for those two operations fails the SPEC section 7 dependency bar - the
// same reasoning that put SHA-256 in-tree for divergence reports.
//
// The extractor is a real scanner, not a substring search: it walks the
// object token by token, skipping nested values of any type, and decodes
// escape sequences (including \uXXXX surrogate pairs) to UTF-8. Response
// bytes land in traces verbatim, so decoding must be exact; anything
// malformed is a nullopt verdict, never a guess.

namespace detail {

class Scanner {
 public:
  explicit Scanner(std::string_view text) : text_(text) {}

  void skip_ws() {
    while (pos_ < text_.size() && is_ws(text_[pos_])) {
      ++pos_;
    }
  }

  [[nodiscard]] bool at_end() const { return pos_ == text_.size(); }
  [[nodiscard]] char peek() const { return text_[pos_]; }

  bool consume(char c) {
    if (pos_ < text_.size() && text_[pos_] == c) {
      ++pos_;
      return true;
    }
    return false;
  }

  // Parses a JSON string literal at the cursor. When out is non-null the
  // decoded bytes are appended; escapes are validated either way.
  bool parse_string(std::string* out) {
    if (!consume('"')) {
      return false;
    }
    while (pos_ < text_.size()) {
      const auto c = static_cast<unsigned char>(text_[pos_]);
      if (c == '"') {
        ++pos_;
        return true;
      }
      if (c < 0x20) {
        return false; // raw control character: RFC 8259 requires escaping
      }
      if (c != '\\') {
        if (out != nullptr) {
          out->push_back(static_cast<char>(c));
        }
        ++pos_;
        continue;
      }
      ++pos_;
      if (pos_ == text_.size()) {
        return false;
      }
      const char escape = text_[pos_++];
      switch (escape) {
      case '"':
      case '\\':
      case '/':
        if (out != nullptr) {
          out->push_back(escape);
        }
        break;
      case 'b':
        if (out != nullptr) {
          out->push_back('\b');
        }
        break;
      case 'f':
        if (out != nullptr) {
          out->push_back('\f');
        }
        break;
      case 'n':
        if (out != nullptr) {
          out->push_back('\n');
        }
        break;
      case 'r':
        if (out != nullptr) {
          out->push_back('\r');
        }
        break;
      case 't':
        if (out != nullptr) {
          out->push_back('\t');
        }
        break;
      case 'u': {
        std::uint32_t code_point = 0;
        if (!parse_hex4(code_point)) {
          return false;
        }
        if (code_point >= 0xD800 && code_point <= 0xDBFF) {
          // High surrogate: the low half must follow immediately.
          std::uint32_t low = 0;
          if (!consume('\\') || !consume('u') || !parse_hex4(low) || low < 0xDC00 || low > 0xDFFF) {
            return false;
          }
          code_point = 0x10000 + ((code_point - 0xD800) << 10) + (low - 0xDC00);
        } else if (code_point >= 0xDC00 && code_point <= 0xDFFF) {
          return false; // lone low surrogate
        }
        if (out != nullptr) {
          append_utf8(*out, code_point);
        }
        break;
      }
      default:
        return false;
      }
    }
    return false; // unterminated
  }

  // Skips one complete JSON value of any type. Bracket kinds are counted,
  // not matched pairwise: this is a skipper, not a validator, and on
  // malformed input the caller's extraction fails to nullopt.
  bool skip_value() {
    std::size_t depth = 0;
    for (;;) {
      skip_ws();
      if (at_end()) {
        return false;
      }
      const char c = peek();
      if (c == '"') {
        if (!parse_string(nullptr)) {
          return false;
        }
      } else if (c == '{' || c == '[') {
        ++depth;
        ++pos_;
        continue;
      } else if (c == '}' || c == ']') {
        if (depth == 0) {
          return false;
        }
        --depth;
        ++pos_;
      } else if (c == ',' || c == ':') {
        if (depth == 0) {
          return false;
        }
        ++pos_;
        continue;
      } else {
        if (!skip_primitive()) {
          return false;
        }
      }
      if (depth == 0) {
        return true;
      }
    }
  }

 private:
  static bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

  static bool is_primitive_char(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '+' ||
           c == '-' || c == '.';
  }

  bool skip_primitive() {
    const std::size_t start = pos_;
    while (pos_ < text_.size() && is_primitive_char(text_[pos_])) {
      ++pos_;
    }
    return pos_ > start;
  }

  bool parse_hex4(std::uint32_t& out) {
    if (text_.size() - pos_ < 4) {
      return false;
    }
    out = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = text_[pos_++];
      out <<= 4;
      if (c >= '0' && c <= '9') {
        out |= static_cast<std::uint32_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        out |= static_cast<std::uint32_t>(c - 'a' + 10);
      } else if (c >= 'A' && c <= 'F') {
        out |= static_cast<std::uint32_t>(c - 'A' + 10);
      } else {
        return false;
      }
    }
    return true;
  }

  static void append_utf8(std::string& out, std::uint32_t code_point) {
    if (code_point < 0x80) {
      out.push_back(static_cast<char>(code_point));
    } else if (code_point < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
      out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else if (code_point < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
      out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
      out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
  }

  std::string_view text_;
  std::size_t pos_ = 0;
};

} // namespace detail

// Appends s as a JSON string literal, quotes included. Escapes the two
// mandatory characters and controls below 0x20; everything else, including
// non-ASCII UTF-8, passes through verbatim (RFC 8259 permits raw UTF-8).
inline void append_string_literal(std::string& out, std::string_view s) {
  constexpr char kHex[] = "0123456789abcdef";
  out.push_back('"');
  for (const char raw : s) {
    const auto c = static_cast<unsigned char>(raw);
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (c < 0x20) {
        out += "\\u00";
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0xF]);
      } else {
        out.push_back(raw);
      }
    }
  }
  out.push_back('"');
}

// Extracts the value of the first top-level field named key from a JSON
// object, provided that value is a string. Returns nullopt on malformed
// input, a missing key, or a non-string value.
[[nodiscard]] inline std::optional<std::string> string_field(std::string_view object,
                                                             std::string_view key) {
  detail::Scanner scanner(object);
  scanner.skip_ws();
  if (!scanner.consume('{')) {
    return std::nullopt;
  }
  scanner.skip_ws();
  if (scanner.consume('}')) {
    return std::nullopt; // empty object: key absent
  }
  for (;;) {
    std::string name;
    scanner.skip_ws();
    if (!scanner.parse_string(&name)) {
      return std::nullopt;
    }
    scanner.skip_ws();
    if (!scanner.consume(':')) {
      return std::nullopt;
    }
    scanner.skip_ws();
    if (name == key) {
      if (scanner.at_end() || scanner.peek() != '"') {
        return std::nullopt; // present but not a string
      }
      std::string value;
      if (!scanner.parse_string(&value)) {
        return std::nullopt;
      }
      return value;
    }
    if (!scanner.skip_value()) {
      return std::nullopt;
    }
    scanner.skip_ws();
    if (scanner.consume(',')) {
      continue;
    }
    return std::nullopt; // closing brace or malformed: key not present
  }
}

} // namespace replayarena::json
