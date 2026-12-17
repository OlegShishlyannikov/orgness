#include "util/text.hpp"

#include <cstdint>

namespace orgness::util {

namespace {

template <typename IndexT>
bool FoldOneUtf8Codepoint(std::string_view input,
                          size_t& i,
                          std::string& out,
                          std::vector<IndexT>* map_out) {
  const auto b0 = static_cast<unsigned char>(input[i]);
  if (b0 < 0x80u) {
    out.push_back(ToLowerAsciiChar(static_cast<char>(b0)));
    if (map_out) {
      map_out->push_back(static_cast<IndexT>(i));
    }
    ++i;
    return true;
  }
  if ((b0 == 0xD0u || b0 == 0xD1u) && i + 1 < input.size()) {
    const auto b1 = static_cast<unsigned char>(input[i + 1]);
    if ((b1 & 0xC0u) == 0x80u) {
      const uint32_t cp =
          (static_cast<uint32_t>(b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
      uint32_t folded = cp;
      if (cp >= 0x0410u && cp <= 0x042Fu) {
        folded = cp + 0x20u;  // Cyrillic А..Я -> а..я
      } else if (cp == 0x0401u) {
        folded = 0x0451u;  // Cyrillic Ё -> ё
      }
      out.push_back(static_cast<char>(0xC0u | ((folded >> 6) & 0x1Fu)));
      out.push_back(static_cast<char>(0x80u | (folded & 0x3Fu)));
      if (map_out) {
        map_out->push_back(static_cast<IndexT>(i));
        map_out->push_back(static_cast<IndexT>(i));
      }
      i += 2;
      return true;
    }
  }
  out.push_back(static_cast<char>(b0));
  if (map_out) {
    map_out->push_back(static_cast<IndexT>(i));
  }
  ++i;
  return false;
}

}  // namespace

bool ContainsIgnoreCaseAscii(std::string_view haystack,
                             std::string_view needle) noexcept {
  if (needle.empty() || needle.size() > haystack.size()) {
    return false;
  }
  return !std::ranges::search(haystack, needle, [](char a, char b) noexcept {
            return ToLowerAsciiChar(a) == ToLowerAsciiChar(b);
          }).empty();
}

std::string ToUpperAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    out.push_back(ToUpperAsciiChar(c));
  }
  return out;
}

std::string ToLowerAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    out.push_back(ToLowerAsciiChar(c));
  }
  return out;
}

std::string FoldCaseUtf8(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (size_t i = 0; i < input.size();) {
    (void)FoldOneUtf8Codepoint<size_t>(input, i, out, nullptr);
  }
  return out;
}

std::string FoldCaseUtf8WithMap(std::string_view input,
                                std::vector<size_t>& folded_to_raw) {
  std::string out;
  out.reserve(input.size());
  folded_to_raw.clear();
  folded_to_raw.reserve(input.size());
  for (size_t i = 0; i < input.size();) {
    (void)FoldOneUtf8Codepoint(input, i, out, &folded_to_raw);
  }
  return out;
}

std::string FoldCaseUtf8WithMap(std::string_view input,
                                std::vector<uint32_t>& folded_to_raw) {
  std::string out;
  out.reserve(input.size());
  folded_to_raw.clear();
  folded_to_raw.reserve(input.size());
  for (size_t i = 0; i < input.size();) {
    (void)FoldOneUtf8Codepoint(input, i, out, &folded_to_raw);
  }
  return out;
}

std::string TruncateUtf8Prefix(std::string_view s, size_t max_bytes) {
  if (s.size() <= max_bytes) {
    return std::string(s);
  }
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
    --cut;
  }
  return std::string(s.substr(0, cut));
}

std::string TruncateUtf8Suffix(std::string_view s, size_t max_bytes) {
  if (s.size() <= max_bytes) {
    return std::string(s);
  }
  size_t start = s.size() - max_bytes;
  while (start < s.size() &&
         (static_cast<unsigned char>(s[start]) & 0xC0u) == 0x80u) {
    ++start;
  }
  return std::string(s.substr(start));
}

std::string SanitizeUtf8(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  constexpr std::string_view kReplacement = "\xEF\xBF\xBD";
  auto is_cont = [](unsigned char c) noexcept { return (c & 0xC0u) == 0x80u; };

  for (size_t i = 0; i < s.size();) {
    const auto b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80u) {
      out.push_back(static_cast<char>(b0));
      ++i;
    } else if (b0 >= 0xC2u && b0 <= 0xDFu && i + 1 < s.size() &&
               is_cont(static_cast<unsigned char>(s[i + 1]))) {
      out.append(s.substr(i, 2));
      i += 2;
    } else if (b0 >= 0xE0u && b0 <= 0xEFu && i + 2 < s.size()) {
      const auto b1 = static_cast<unsigned char>(s[i + 1]);
      const auto b2 = static_cast<unsigned char>(s[i + 2]);
      const bool valid_b1 =
          (b0 == 0xE0u) ? (b1 >= 0xA0u && b1 <= 0xBFu)
          : (b0 == 0xEDu) ? (b1 >= 0x80u && b1 <= 0x9Fu)
                          : is_cont(b1);
      if (valid_b1 && is_cont(b2)) {
        out.append(s.substr(i, 3));
        i += 3;
      } else {
        out.append(kReplacement);
        ++i;
      }
    } else if (b0 >= 0xF0u && b0 <= 0xF4u && i + 3 < s.size()) {
      const auto b1 = static_cast<unsigned char>(s[i + 1]);
      const auto b2 = static_cast<unsigned char>(s[i + 2]);
      const auto b3 = static_cast<unsigned char>(s[i + 3]);
      const bool valid_b1 =
          (b0 == 0xF0u) ? (b1 >= 0x90u && b1 <= 0xBFu)
          : (b0 == 0xF4u) ? (b1 >= 0x80u && b1 <= 0x8Fu)
                          : is_cont(b1);
      if (valid_b1 && is_cont(b2) && is_cont(b3)) {
        out.append(s.substr(i, 4));
        i += 4;
      } else {
        out.append(kReplacement);
        ++i;
      }
    } else {
      out.append(kReplacement);
      ++i;
    }
  }
  return out;
}

std::vector<std::string_view> SplitLinesView(std::string_view text) {
  std::vector<std::string_view> lines;
  if (text.empty()) {
    return lines;
  }
  for (auto part : text | std::views::split('\n')) {
    std::string_view line(part.begin(), part.end());
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    lines.push_back(line);
  }
  return lines;
}

std::vector<std::string> SplitShellWords(std::string_view spec) {
  std::vector<std::string> out;
  std::string cur;
  bool in_token = false;
  char quote = '\0';
  for (size_t i = 0; i < spec.size(); ++i) {
    const char c = spec[i];
    if (quote != '\0') {
      if (c == quote) {
        quote = '\0';
      } else if (c == '\\' && quote == '"' && i + 1 < spec.size()) {
        cur.push_back(spec[++i]);
      } else {
        cur.push_back(c);
      }
      continue;
    }
    if (c == '\'' || c == '"') {
      quote = c;
      in_token = true;
    } else if (IsAsciiSpace(c)) {
      if (in_token) {
        out.push_back(std::move(cur));
        cur.clear();
        in_token = false;
      }
    } else if (c == '\\' && i + 1 < spec.size()) {
      cur.push_back(spec[++i]);
      in_token = true;
    } else {
      cur.push_back(c);
      in_token = true;
    }
  }
  if (in_token) {
    out.push_back(std::move(cur));
  }
  return out;
}

}  // namespace orgness::util
