#include "util/checkpoints.hpp"

#include "util/atomic_fs.hpp"
#include "util/reflect.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <vector>

namespace orgness::util {

namespace {

namespace fs = std::filesystem;

std::atomic<uint64_t> g_cp_seq{1};

constexpr std::array<uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
    0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
    0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
    0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
    0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
    0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
    0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
    0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

constexpr uint32_t Rotr(uint32_t x, uint32_t n) noexcept {
  return (x >> n) | (x << (32u - n));
}

std::string UtcTimestampNow() {
  const auto tt =
      std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm utc{};
  ::gmtime_r(&tt, &utc);
  char buf[80];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
                utc.tm_min, utc.tm_sec);
  return buf;
}

std::string MakeCheckpointId() {
  const uint64_t ms = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  const uint64_t seq = g_cp_seq.fetch_add(1, std::memory_order_relaxed);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "cp-%llx-%llu",
                static_cast<unsigned long long>(ms),
                static_cast<unsigned long long>(seq));
  return buf;
}

bool IsSafeCheckpointId(std::string_view id) noexcept {
  if (id.empty() || id.size() > 64) {
    return false;
  }
  return std::ranges::all_of(id, [](char c) noexcept {
    return IsAsciiAlnum(c) || c == '-' || c == '_';
  });
}

}  // namespace

std::string Sha256Hex(std::string_view data) {
  std::array<uint32_t, 8> h = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
  };
  const uint64_t bit_len = static_cast<uint64_t>(data.size()) * 8u;

  auto process_block = [&](const uint8_t* blk) {
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(blk[i * 4]) << 24) |
             (static_cast<uint32_t>(blk[i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(blk[i * 4 + 2]) << 8) |
             static_cast<uint32_t>(blk[i * 4 + 3]);
    }
    for (size_t i = 16; i < 64; ++i) {
      const uint32_t s0 =
          Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 =
          Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (size_t i = 0; i < 64; ++i) {
      const uint32_t s1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
      const uint32_t ch = (e & f) ^ ((~e) & g);
      const uint32_t t1 = hh + s1 + ch + kSha256K[i] + w[i];
      const uint32_t s0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t t2 = s0 + maj;
      hh = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  };

  // Stream full 64-byte blocks in-place without duplicating the input buffer.
  size_t off = 0;
  const auto* bytes = reinterpret_cast<const uint8_t*>(data.data());
  while (off + 64 <= data.size()) {
    process_block(bytes + off);
    off += 64;
  }

  std::array<uint8_t, 128> tail{};
  const size_t rem = data.size() - off;
  for (size_t i = 0; i < rem; ++i) {
    tail[i] = bytes[off + i];
  }
  tail[rem] = 0x80u;
  const size_t total_tail = (rem < 56) ? 64 : 128;
  for (int i = 0; i < 8; ++i) {
    tail[total_tail - 8 + static_cast<size_t>(i)] =
        static_cast<uint8_t>((bit_len >> ((7 - i) * 8)) & 0xffu);
  }
  process_block(tail.data());
  if (total_tail == 128) {
    process_block(tail.data() + 64);
  }

  char hex[65];
  for (size_t i = 0; i < 8; ++i) {
    std::snprintf(hex + i * 8, 9, "%08x", h[i]);
  }
  return std::string(hex, 64);
}

fs::path CheckpointsDirForSession(const fs::path& session_path) {
  return ArtifactsDirForSession(session_path) / "checkpoints";
}

std::optional<std::string> SaveFileCheckpoint(
    const fs::path& session_path,
    std::string_view rel_path,
    bool existed_before,
    std::string_view before_bytes,
    std::string_view after_bytes,
    std::string* error_out) {
  if (session_path.empty() || rel_path.empty()) {
    return std::nullopt;
  }
  const std::string id = MakeCheckpointId();
  const fs::path dir = CheckpointsDirForSession(session_path) / id;
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    if (error_out) {
      *error_out = ec.message();
    }
    return std::nullopt;
  }
  if (existed_before) {
    const auto saved_blob = WriteFileAtomic(dir / "before.blob", before_bytes,
                                            /*preserve_mode=*/false);
    if (!saved_blob) {
      if (error_out) {
        *error_out = saved_blob.error().message;
      }
      return std::nullopt;
    }
  }
  const CheckpointMeta meta{
      .id = id,
      .rel_path = std::string(rel_path),
      .existed_before = existed_before,
      .sha256_before = existed_before ? Sha256Hex(before_bytes) : std::string{},
      .sha256_after = Sha256Hex(after_bytes),
      .timestamp = UtcTimestampNow(),
  };
  const auto saved_meta = WriteFileAtomic(
      dir / "meta.json", ToJson(meta).dump(2) + "\n", /*preserve_mode=*/false);
  if (!saved_meta) {
    if (error_out) {
      *error_out = saved_meta.error().message;
    }
    return std::nullopt;
  }
  return id;
}

std::optional<CheckpointMeta> LoadFileCheckpointMeta(
    const fs::path& session_path,
    std::string_view checkpoint_id) {
  if (session_path.empty() || !IsSafeCheckpointId(checkpoint_id)) {
    return std::nullopt;
  }
  const fs::path meta_path =
      CheckpointsDirForSession(session_path) / std::string(checkpoint_id) /
      "meta.json";
  const auto raw = ReadFileAll(meta_path);
  if (!raw) {
    return std::nullopt;
  }
  const auto j = nlohmann::json::parse(*raw, nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    return std::nullopt;
  }
  auto parsed = FromJson<CheckpointMeta>(j);
  if (!parsed) {
    return std::nullopt;
  }
  CheckpointMeta m = std::move(*parsed);
  if (m.id.empty()) {
    m.id = std::string(checkpoint_id);
  }
  // Security: reject tampered meta.json whose id escapes or disagrees with the
  // requested checkpoint directory.
  if (!IsSafeCheckpointId(m.id) || m.id != checkpoint_id ||
      m.rel_path.empty()) {
    return std::nullopt;
  }
  return m;
}

RevertResult RevertFileCheckpoint(const fs::path& session_path,
                                  const fs::path& workspace_dir,
                                  std::string_view checkpoint_id,
                                  bool force) {
  const auto meta = LoadFileCheckpointMeta(session_path, checkpoint_id);
  if (!meta.has_value()) {
    return {RevertResult::Status::Missing, {}, "checkpoint not found"};
  }
  const auto resolved = ResolveWithinWorkspace(
      workspace_dir, meta->rel_path, /*allow_workspace_root=*/false);
  if (!resolved) {
    return {RevertResult::Status::Error, meta->rel_path,
            resolved.error().message};
  }
  const fs::path& target = *resolved;

  std::error_code ec;
  if (!force) {
    const bool exists_now = fs::exists(target, ec);
    if (!exists_now) {
      return {RevertResult::Status::Conflict, meta->rel_path,
              "file was deleted after model edit"};
    }
    const auto cur_bytes = ReadFileAll(target);
    if (!cur_bytes) {
      return {RevertResult::Status::Error, meta->rel_path,
              "cannot read current file"};
    }
    if (!meta->sha256_after.empty() &&
        Sha256Hex(*cur_bytes) != meta->sha256_after) {
      return {RevertResult::Status::Conflict, meta->rel_path,
              "file was modified after model edit"};
    }
  }

  if (!meta->existed_before) {
    fs::remove(target, ec);
    if (ec) {
      return {RevertResult::Status::Error, meta->rel_path,
              "failed to delete created file: " + ec.message()};
    }
    return {RevertResult::Status::Ok, meta->rel_path,
            "deleted " + meta->rel_path};
  }

  const fs::path blob_path =
      CheckpointsDirForSession(session_path) / std::string(checkpoint_id) /
      "before.blob";
  const auto before_bytes = ReadFileAll(blob_path);
  if (!before_bytes) {
    return {RevertResult::Status::Missing, meta->rel_path,
            "checkpoint snapshot blob missing"};
  }
  if (!meta->sha256_before.empty() &&
      Sha256Hex(*before_bytes) != meta->sha256_before) {
    return {RevertResult::Status::Error, meta->rel_path,
            "checkpoint snapshot integrity check failed (sha256_before mismatch)"};
  }
  const auto saved = WriteFileAtomic(target, *before_bytes,
                                     /*preserve_mode=*/true);
  if (!saved) {
    return {RevertResult::Status::Error, meta->rel_path,
            saved.error().message};
  }
  return {RevertResult::Status::Ok, meta->rel_path,
          "restored " + meta->rel_path};
}

}  // namespace orgness::util
