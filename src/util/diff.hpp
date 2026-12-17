#pragma once

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace orgness::util {

struct DiffResult {
  std::string text;
  size_t added = 0;
  size_t removed = 0;
};

[[nodiscard]] DiffResult MakeUnifiedDiff(std::string_view rel_path,
                                         std::string_view old_text,
                                         std::string_view new_text,
                                         bool is_new_file = false,
                                         size_t context_lines = 3);

[[nodiscard]] std::string DiffStatsSuffix(const DiffResult& d);

// Byte-exact reversible patch hunk computed over EOL-preserving line chunks.
struct PatchHunk {
  size_t old_offset = 0;
  size_t new_offset = 0;
  std::string removed;
  std::string inserted;
};

struct TextPatch {
  std::vector<PatchHunk> hunks;
  size_t removed_lines = 0;
  size_t added_lines = 0;

  [[nodiscard]] bool Empty() const noexcept { return hunks.empty(); }
  [[nodiscard]] size_t ByteSize() const noexcept;
};

[[nodiscard]] TextPatch ComputeTextPatch(std::string_view before,
                                         std::string_view after);

[[nodiscard]] std::expected<std::string, std::string> ApplyPatchForward(
    std::string_view before,
    const TextPatch& patch);

[[nodiscard]] std::expected<std::string, std::string> ApplyPatchBackward(
    std::string_view after,
    const TextPatch& patch);

}  // namespace orgness::util
