#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace orgness::util {

enum class FsErrorKind {
  IoError,
  ExternalConflict,
  EscapesWorkspace,
  InvalidPath,
};

struct FsError {
  FsErrorKind kind = FsErrorKind::IoError;
  std::string message;
};

// Expands a leading "~" or "~/" using $HOME.
[[nodiscard]] std::filesystem::path ExpandTilde(std::string_view raw);

// Canonicalizes candidate_path relative to workspace_dir and verifies it stays
// inside workspace_dir (following symlinks via weakly_canonical and checking
// path components rather than raw string prefixes).
[[nodiscard]] std::expected<std::filesystem::path, FsError>
ResolveWithinWorkspace(const std::filesystem::path& workspace_dir,
                       std::string_view candidate_path,
                       bool allow_workspace_root = false);

// Reads an entire file in binary mode.
[[nodiscard]] std::expected<std::string, FsError> ReadFileAll(
    const std::filesystem::path& path);

// Atomically writes `content` to `path` using a unique O_EXCL|O_NOFOLLOW temp
// file, preserving existing permission bits (or enforcing 0600 when
// `private_mode` is true), fsyncing file + parent directory.
[[nodiscard]] std::expected<void, FsError> WriteFileAtomic(
    const std::filesystem::path& path,
    std::string_view content,
    bool preserve_mode = true,
    bool private_mode = false);

// Atomically writes `content` to `path` after verifying current disk bytes
// match `expected_disk_content` (unless `force` is true).
[[nodiscard]] std::expected<void, FsError> WriteFileAtomicChecked(
    const std::filesystem::path& path,
    std::string_view content,
    std::string_view expected_disk_content,
    bool force = false);

// Returns `<session_dir>/<stem>.artifacts` for a session `.org` file.
[[nodiscard]] std::filesystem::path ArtifactsDirForSession(
    const std::filesystem::path& session_path);

}  // namespace orgness::util
