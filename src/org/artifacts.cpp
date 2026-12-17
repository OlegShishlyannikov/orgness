#include "org/document.hpp"
#include "org/internal.hpp"
#include "util/atomic_fs.hpp"

#include <ctime>

namespace orgness::org {

namespace {

namespace fs = std::filesystem;

SaveResult ToSaveResult(const std::expected<void, util::FsError>& res) {
  if (res) {
    return {SaveStatus::Ok, ""};
  }
  const SaveStatus st =
      (res.error().kind == util::FsErrorKind::ExternalConflict)
          ? SaveStatus::ExternalConflict
          : SaveStatus::Error;
  return {st, res.error().message};
}

std::string CleanUserPath(std::string_view raw) {
  std::string s = detail::SanitizeSingleLine(raw);
  if (s.size() >= 2 && ((s.front() == '\'' && s.back() == '\'') ||
                        (s.front() == '"' && s.back() == '"'))) {
    s = s.substr(1, s.size() - 2);
  }
  return util::ExpandTilde(s).string();
}

std::string SanitizeFilenamePart(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  for (char c : name) {
    const auto uc = static_cast<unsigned char>(c);
    if (c == '/' || c == '\\' || c == '[' || c == ']' || uc < 0x20 ||
        uc == 0x7F) {
      out.push_back('_');
    } else {
      out.push_back(c);
    }
  }
  while (!out.empty() && out.front() == '.') {
    out.erase(out.begin());
  }
  return out.empty() ? std::string("attachment") : out;
}

fs::path UniqueArtifactTarget(const fs::path& artifacts_dir,
                              const fs::path& source_path) {
  const std::string stem = SanitizeFilenamePart(source_path.stem().string());
  std::string ext = source_path.extension().string();
  for (char& c : ext) {
    const auto uc = static_cast<unsigned char>(c);
    if (c == '/' || c == '\\' || c == '[' || c == ']' || c == ':' ||
        uc < 0x20 || uc == 0x7F) {
      c = '_';
    }
  }
  std::error_code ec;
  fs::path candidate = artifacts_dir / (stem + ext);
  for (int suffix = 2; fs::exists(candidate, ec); ++suffix) {
    candidate = artifacts_dir / (stem + "-" + std::to_string(suffix) + ext);
  }
  return candidate;
}

std::string FormatRelativeArtifactLink(const fs::path& session_path,
                                       const fs::path& file_path) {
  const std::string dir_name =
      ArtifactsDirForSession(session_path).filename().string();
  return "file:" + dir_name + "/" + file_path.filename().string();
}

}  // namespace

fs::path ArtifactsDirForSession(const fs::path& session_path) {
  return util::ArtifactsDirForSession(session_path);
}

AttachResult AttachFileToArtifacts(const fs::path& session_path,
                                   std::string_view raw_source_path) {
  const std::string cleaned = CleanUserPath(raw_source_path);
  if (cleaned.empty()) {
    return {"", "empty path"};
  }
  const fs::path src(cleaned);
  std::error_code ec;
  if (!fs::is_regular_file(src, ec)) {
    return {"", "file not found"};
  }
  const fs::path dir = ArtifactsDirForSession(session_path);
  fs::create_directories(dir, ec);
  if (ec) {
    return {"", "cannot create artifacts dir"};
  }
  const fs::path same_slot = dir / src.filename();
  if (fs::exists(same_slot, ec) && fs::equivalent(src, same_slot, ec)) {
    return {FormatRelativeArtifactLink(session_path, same_slot), ""};
  }
  const fs::path dst = UniqueArtifactTarget(dir, src);
  if (!fs::copy_file(src, dst, fs::copy_options::none, ec)) {
    return {"", "copy failed: " + ec.message()};
  }
  return {FormatRelativeArtifactLink(session_path, dst), ""};
}

AttachResult WriteBytesToArtifacts(const fs::path& session_path,
                                   std::string_view prefix,
                                   std::string_view extension,
                                   std::string_view bytes) {
  if (session_path.empty()) {
    return {"", "no file path for media"};
  }
  const fs::path dir = ArtifactsDirForSession(session_path);
  const std::time_t now = std::time(nullptr);
  std::tm tm_buf{};
  ::localtime_r(&now, &tm_buf);
  char stamp[32];
  std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm_buf);
  const uint64_t seq =
      detail::GlobalIdSeq().fetch_add(1, std::memory_order_relaxed);
  std::string filename(prefix.empty() ? "artifact" : prefix);
  filename += "-";
  filename += stamp;
  filename += "-";
  filename += std::to_string(seq);
  if (!extension.empty()) {
    if (extension.front() != '.') {
      filename.push_back('.');
    }
    filename.append(extension);
  }
  const fs::path dst = UniqueArtifactTarget(dir, filename);
  const auto saved =
      util::WriteFileAtomic(dst, bytes, /*preserve_mode=*/false);
  if (!saved) {
    return {"", saved.error().message};
  }
  return {FormatRelativeArtifactLink(session_path, dst), ""};
}

AttachResult WriteClipboardPngToArtifacts(const fs::path& session_path,
                                          std::string_view png_bytes) {
  static constexpr std::string_view kPngSig("\x89PNG\r\n\x1a\n", 8);
  if (png_bytes.size() < kPngSig.size() || !png_bytes.starts_with(kPngSig)) {
    return {"", "no png in clipboard"};
  }
  return WriteBytesToArtifacts(session_path, "clip", "png", png_bytes);
}

SaveResult WriteFileAtomicSimple(const fs::path& path,
                                 std::string_view content) {
  return ToSaveResult(util::WriteFileAtomic(path, content, /*preserve_mode=*/true));
}

SaveResult SaveOrgAtomic(const fs::path& path,
                         std::string_view content,
                         const std::string& expected_disk_content,
                         bool force) {
  return ToSaveResult(util::WriteFileAtomicChecked(path, content,
                                                   expected_disk_content,
                                                   force));
}

}  // namespace orgness::org
