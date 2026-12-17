#include "util/codec.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <zstd.h>

namespace orgness::util {

namespace {

constexpr std::array<int8_t, 256> MakeBase64DecodeTable() {
  std::array<int8_t, 256> t{};
  t.fill(-1);
  for (int i = 'A'; i <= 'Z'; ++i) t[static_cast<size_t>(i)] = static_cast<int8_t>(i - 'A');
  for (int i = 'a'; i <= 'z'; ++i) t[static_cast<size_t>(i)] = static_cast<int8_t>(i - 'a' + 26);
  for (int i = '0'; i <= '9'; ++i) t[static_cast<size_t>(i)] = static_cast<int8_t>(i - '0' + 52);
  t[static_cast<size_t>('+')] = 62;
  t[static_cast<size_t>('/')] = 63;
  return t;
}

constexpr auto kB64Decode = MakeBase64DecodeTable();

struct ZstdDCtxDeleter {
  void operator()(ZSTD_DCtx* p) const noexcept {
    if (p) {
      ZSTD_freeDCtx(p);
    }
  }
};

}  // namespace

std::string Base64Encode(std::string_view data) {
  static constexpr char kTab[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((data.size() + 2) / 3) * 4);
  size_t i = 0;
  while (i + 3 <= data.size()) {
    const uint32_t v =
        (static_cast<uint32_t>(static_cast<unsigned char>(data[i])) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(data[i + 1])) << 8) |
        static_cast<uint32_t>(static_cast<unsigned char>(data[i + 2]));
    out.push_back(kTab[(v >> 18) & 0x3F]);
    out.push_back(kTab[(v >> 12) & 0x3F]);
    out.push_back(kTab[(v >> 6) & 0x3F]);
    out.push_back(kTab[v & 0x3F]);
    i += 3;
  }
  const size_t rem = data.size() - i;
  if (rem == 1) {
    const uint32_t v =
        static_cast<uint32_t>(static_cast<unsigned char>(data[i])) << 16;
    out.push_back(kTab[(v >> 18) & 0x3F]);
    out.push_back(kTab[(v >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2) {
    const uint32_t v =
        (static_cast<uint32_t>(static_cast<unsigned char>(data[i])) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(data[i + 1])) << 8);
    out.push_back(kTab[(v >> 18) & 0x3F]);
    out.push_back(kTab[(v >> 12) & 0x3F]);
    out.push_back(kTab[(v >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

std::expected<std::string, std::string> Base64Decode(std::string_view encoded) {
  std::string out;
  out.reserve((encoded.size() / 4) * 3);

  uint32_t buf = 0;
  int quad_pos = 0;
  int pad_count = 0;
  bool seen_pad = false;

  for (char ch : encoded) {
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
      continue;
    }
    if (ch == '=') {
      if (quad_pos < 2) {
        return std::unexpected("invalid base64 padding position");
      }
      seen_pad = true;
      ++pad_count;
      buf <<= 6;
      ++quad_pos;
    } else {
      if (seen_pad) {
        return std::unexpected("unexpected base64 data after padding");
      }
      const int8_t val = kB64Decode[static_cast<unsigned char>(ch)];
      if (val < 0) {
        return std::unexpected("invalid base64 character");
      }
      buf = (buf << 6) | static_cast<uint32_t>(val);
      ++quad_pos;
    }

    if (quad_pos == 4) {
      if (pad_count == 0) {
        out.push_back(static_cast<char>((buf >> 16) & 0xFF));
        out.push_back(static_cast<char>((buf >> 8) & 0xFF));
        out.push_back(static_cast<char>(buf & 0xFF));
      } else if (pad_count == 1) {
        out.push_back(static_cast<char>((buf >> 16) & 0xFF));
        out.push_back(static_cast<char>((buf >> 8) & 0xFF));
      } else if (pad_count == 2) {
        out.push_back(static_cast<char>((buf >> 16) & 0xFF));
      } else {
        return std::unexpected("excessive base64 padding");
      }
      buf = 0;
      quad_pos = 0;
      pad_count = 0;
    }
  }

  if (quad_pos != 0) {
    return std::unexpected("truncated base64 input");
  }
  return out;
}

std::string WrapFixedWidth(std::string_view text, size_t width) {
  if (width == 0 || text.size() <= width) {
    return std::string(text);
  }
  std::string out;
  out.reserve(text.size() + text.size() / width + 2);
  size_t pos = 0;
  while (pos < text.size()) {
    if (pos > 0) {
      out.push_back('\n');
    }
    const size_t chunk = std::min(width, text.size() - pos);
    out.append(text.substr(pos, chunk));
    pos += chunk;
  }
  return out;
}

std::expected<std::string, std::string> ZstdCompress(std::string_view data,
                                                     int compression_level) {
  const size_t bound = ZSTD_compressBound(data.size());
  if (ZSTD_isError(bound)) {
    return std::unexpected(std::string("zstd compressBound failed: ") +
                           ZSTD_getErrorName(bound));
  }
  std::string out(bound, '\0');
  const size_t n = ZSTD_compress(out.data(), out.size(), data.data(),
                                 data.size(), compression_level);
  if (ZSTD_isError(n)) {
    return std::unexpected(std::string("zstd compress failed: ") +
                           ZSTD_getErrorName(n));
  }
  out.resize(n);
  return out;
}

std::expected<std::string, std::string> ZstdDecompress(
    std::string_view compressed,
    size_t max_output_bytes) {
  if (compressed.empty()) {
    return std::unexpected("empty zstd payload");
  }
  const unsigned long long frame_sz =
      ZSTD_getFrameContentSize(compressed.data(), compressed.size());
  if (frame_sz == ZSTD_CONTENTSIZE_ERROR) {
    return std::unexpected("invalid zstd frame header");
  }
  if (frame_sz != ZSTD_CONTENTSIZE_UNKNOWN && frame_sz > max_output_bytes) {
    return std::unexpected("zstd payload exceeds size limit");
  }

  // Always decompress via streaming API without pre-allocating `frame_sz` from
  // an untrusted header, draining buffered output completely and verifying
  // frame termination (`ret == 0`).
  std::unique_ptr<ZSTD_DCtx, ZstdDCtxDeleter> dctx(ZSTD_createDCtx());
  if (!dctx) {
    return std::unexpected("failed to allocate zstd decompression context");
  }
  ZSTD_inBuffer in_buf{compressed.data(), compressed.size(), 0};
  std::string out;
  if (frame_sz != ZSTD_CONTENTSIZE_UNKNOWN && frame_sz > 0) {
    // Bounded reserve hint (capped at 256 KiB so a forged frame header cannot
    // trigger a multi-megabyte upfront allocation).
    out.reserve(std::min<size_t>(static_cast<size_t>(frame_sz), 262144));
  }
  std::array<char, 16384> chunk{};
  size_t last_ret = 1;
  bool saw_frame_end = false;
  while (true) {
    const size_t prev_in = in_buf.pos;
    ZSTD_outBuffer out_buf{chunk.data(), chunk.size(), 0};
    const size_t ret = ZSTD_decompressStream(dctx.get(), &out_buf, &in_buf);
    if (ZSTD_isError(ret)) {
      return std::unexpected(std::string("zstd decompress failed: ") +
                             ZSTD_getErrorName(ret));
    }
    if (out_buf.pos > max_output_bytes - out.size()) {
      return std::unexpected("zstd payload exceeds size limit");
    }
    out.append(chunk.data(), out_buf.pos);
    last_ret = ret;
    if (ret == 0) {
      saw_frame_end = true;
    }
    const bool more_in = (in_buf.pos < in_buf.size);
    const bool more_out = (out_buf.pos == chunk.size() && ret > 0);
    if (!more_in && !more_out) {
      break;
    }
    if (!more_in && out_buf.pos == 0 && prev_in == in_buf.pos) {
      break;
    }
  }
  if (!saw_frame_end || last_ret != 0) {
    return std::unexpected("truncated or incomplete zstd frame");
  }
  return out;
}

}  // namespace orgness::util
