#pragma once

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>

namespace orgness::util {

// Standard RFC 4648 Base64 encoding/decoding (decoder ignores ASCII whitespace).
[[nodiscard]] std::string Base64Encode(std::string_view data);
[[nodiscard]] std::expected<std::string, std::string> Base64Decode(
    std::string_view encoded);

// Wraps ASCII text into fixed-width lines separated by '\n'.
[[nodiscard]] std::string WrapFixedWidth(std::string_view text,
                                         size_t width = 76);

// Zstandard compression & decompression with hard output-size cap to defend
// against decompression bombs.
[[nodiscard]] std::expected<std::string, std::string> ZstdCompress(
    std::string_view data,
    int compression_level = 6);

[[nodiscard]] std::expected<std::string, std::string> ZstdDecompress(
    std::string_view compressed,
    size_t max_output_bytes = 64 * 1024 * 1024);

}  // namespace orgness::util
