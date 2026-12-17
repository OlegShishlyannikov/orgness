#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

namespace orgness::util {

// Locale-independent ASCII character helpers.
[[nodiscard]] constexpr char ToLowerAsciiChar(char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] constexpr char ToUpperAsciiChar(char c) noexcept {
  return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

[[nodiscard]] constexpr bool IsAsciiHorizSpace(char c) noexcept {
  return c == ' ' || c == '\t';
}

[[nodiscard]] constexpr bool IsAsciiSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' ||
         c == '\f';
}

[[nodiscard]] constexpr bool IsAsciiDigit(char c) noexcept {
  return c >= '0' && c <= '9';
}

[[nodiscard]] constexpr bool IsAsciiAlpha(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

[[nodiscard]] constexpr bool IsAsciiAlnum(char c) noexcept {
  return IsAsciiAlpha(c) || IsAsciiDigit(c);
}

[[nodiscard]] constexpr bool EqualsIgnoreCaseAscii(
    std::string_view a,
    std::string_view b) noexcept {
  return a.size() == b.size() &&
         std::ranges::equal(a, b, [](char x, char y) noexcept {
           return ToLowerAsciiChar(x) == ToLowerAsciiChar(y);
         });
}

[[nodiscard]] constexpr bool StartsWithIgnoreCaseAscii(
    std::string_view s,
    std::string_view prefix) noexcept {
  return s.size() >= prefix.size() &&
         EqualsIgnoreCaseAscii(s.substr(0, prefix.size()), prefix);
}

[[nodiscard]] constexpr std::string_view TrimLeftWs(
    std::string_view sv) noexcept {
  while (!sv.empty() && IsAsciiHorizSpace(sv.front())) {
    sv.remove_prefix(1);
  }
  return sv;
}

[[nodiscard]] constexpr std::string_view TrimRightWs(
    std::string_view sv) noexcept {
  while (!sv.empty() && IsAsciiHorizSpace(sv.back())) {
    sv.remove_suffix(1);
  }
  return sv;
}

[[nodiscard]] constexpr std::string_view TrimWs(std::string_view sv) noexcept {
  return TrimRightWs(TrimLeftWs(sv));
}

[[nodiscard]] constexpr std::string_view TrimLeftAllWs(
    std::string_view sv) noexcept {
  while (!sv.empty() && IsAsciiSpace(sv.front())) {
    sv.remove_prefix(1);
  }
  return sv;
}

[[nodiscard]] constexpr std::string_view TrimRightAllWs(
    std::string_view sv) noexcept {
  while (!sv.empty() && IsAsciiSpace(sv.back())) {
    sv.remove_suffix(1);
  }
  return sv;
}

[[nodiscard]] constexpr std::string_view TrimAllWs(
    std::string_view sv) noexcept {
  return TrimRightAllWs(TrimLeftAllWs(sv));
}

[[nodiscard]] bool ContainsIgnoreCaseAscii(std::string_view haystack,
                                           std::string_view needle) noexcept;
[[nodiscard]] std::string ToUpperAscii(std::string_view sv);
[[nodiscard]] std::string ToLowerAscii(std::string_view sv);

// UTF-8 case folding (ASCII + Cyrillic) with strict continuation-byte validation.
[[nodiscard]] std::string FoldCaseUtf8(std::string_view input);
[[nodiscard]] std::string FoldCaseUtf8WithMap(
    std::string_view input,
    std::vector<size_t>& folded_to_raw);
[[nodiscard]] std::string FoldCaseUtf8WithMap(
    std::string_view input,
    std::vector<uint32_t>& folded_to_raw);

// UTF-8 boundary-safe truncation and sanitization.
[[nodiscard]] std::string TruncateUtf8Prefix(std::string_view s,
                                             size_t max_bytes);
[[nodiscard]] std::string TruncateUtf8Suffix(std::string_view s,
                                             size_t max_bytes);
[[nodiscard]] std::string SanitizeUtf8(std::string_view s);

// Splits on '\n' stripping a single trailing '\r' per line.
[[nodiscard]] std::vector<std::string_view> SplitLinesView(
    std::string_view text);

// Quote- and backslash-aware command tokenizer (POSIX-like, without shell eval).
[[nodiscard]] std::vector<std::string> SplitShellWords(std::string_view spec);

}  // namespace orgness::util
