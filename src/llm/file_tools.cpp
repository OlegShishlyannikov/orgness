#include "llm/file_tools_internal.hpp"

#include "llm/tools.hpp"
#include "util/checkpoints.hpp"
#include "util/diff.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace orgness::llm {

namespace fs = std::filesystem;

namespace {

constexpr int kDefaultReadLines = 400;
constexpr int kMaxReadLines = 400;
constexpr size_t kMaxReadOutputBytes = 32 * 1024;
constexpr size_t kMaxWriteBytes = 2 * 1024 * 1024;
constexpr size_t kMaxEditFileBytes = 4 * 1024 * 1024;

bool IsPathWithinRoot(const fs::path& root, const fs::path& candidate) {
  auto rit = root.begin();
  auto cit = candidate.begin();
  for (; rit != root.end(); ++rit, ++cit) {
    if (cit == candidate.end() || *rit != *cit) {
      return false;
    }
  }
  return true;
}

bool ReadFileBounded(const fs::path& abs,
                     size_t max_bytes,
                     std::string& out,
                     std::string& out_err) {
  std::error_code ec;
  if (fs::is_directory(abs, ec)) {
    out_err = "path is a directory";
    return false;
  }
  const auto sz = fs::file_size(abs, ec);
  if (ec) {
    out_err = "failed to stat file: " + ec.message();
    return false;
  }
  if (sz > max_bytes) {
    out_err = "file exceeds size limit (" + std::to_string(sz) + " > " +
              std::to_string(max_bytes) + " bytes)";
    return false;
  }
  std::ifstream in(abs, std::ios::binary);
  if (!in) {
    out_err = "failed to open file for reading";
    return false;
  }
  out.resize(static_cast<size_t>(sz));
  if (sz > 0) {
    in.read(out.data(), static_cast<std::streamsize>(sz));
    if (!in && !in.eof()) {
      out_err = "failed while reading file";
      return false;
    }
    out.resize(static_cast<size_t>(in.gcount()));
  }
  return true;
}

ToolOutput HandleReadFile(const nlohmann::json& args, const ToolContext& ctx) {
  const std::string raw_path =
      (args.contains("path") && args["path"].is_string())
          ? args["path"].get<std::string>()
          : std::string{};
  fs::path abs;
  std::string rel;
  std::string err;
  if (!detail::ResolveWorkspacePath(ctx.workspace_dir, raw_path,
                                    /*must_exist=*/true, abs, rel, err)) {
    return detail::FileError(err, raw_path);
  }
  std::error_code ec;
  if (fs::is_directory(abs, ec)) {
    return detail::FileError("path is a directory: " + rel, rel);
  }
  if (!fs::is_regular_file(abs, ec)) {
    return detail::FileError("path is not a regular file: " + rel, rel);
  }
  constexpr uintmax_t kMaxReadFileBytes = 16u * 1024u * 1024u;
  std::error_code sz_ec;
  const auto fsz = fs::file_size(abs, sz_ec);
  if (!sz_ec && fsz > kMaxReadFileBytes) {
    return detail::FileError("file too large for read_file (" +
                                 std::to_string(fsz) + " bytes; limit " +
                                 std::to_string(kMaxReadFileBytes) +
                                 " bytes): " + rel,
                             rel);
  }

  std::ifstream in(abs, std::ios::binary);
  if (!in) {
    return detail::FileError("failed to open file: " + rel, rel);
  }
  char probe[detail::kBinaryProbeBytes];
  in.read(probe, sizeof(probe));
  const auto probed = static_cast<size_t>(in.gcount());
  if (detail::LooksBinary(std::string_view(probe, probed))) {
    return detail::FileError("cannot read binary file as text: " + rel, rel);
  }
  in.clear();
  in.seekg(0);

  const bool has_range =
      args.contains("start_line") || args.contains("end_line");
  constexpr int64_t kMaxSafeLine = 100'000'000;
  int64_t start_line = 1;
  if (args.contains("start_line") && args["start_line"].is_number_integer()) {
    start_line = std::clamp<int64_t>(args["start_line"].get<int64_t>(), 1,
                                     kMaxSafeLine);
  }
  int64_t requested_end = start_line + kDefaultReadLines - 1;
  if (args.contains("end_line") && args["end_line"].is_number_integer()) {
    requested_end = std::clamp<int64_t>(args["end_line"].get<int64_t>(),
                                        start_line, kMaxSafeLine);
  }
  const int64_t end_line =
      std::min<int64_t>(requested_end, start_line + kMaxReadLines - 1);

  std::ostringstream body;
  std::string line;
  int64_t line_no = 0;
  int64_t emitted_first = 0;
  int64_t emitted_last = 0;
  bool capped_bytes = false;
  size_t emitted_bytes = 0;
  while (std::getline(in, line)) {
    ++line_no;
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line_no < start_line || line_no > end_line) {
      continue;
    }
    const std::string formatted =
        std::to_string(line_no) + ": " + line + "\n";
    if (emitted_bytes + formatted.size() > kMaxReadOutputBytes &&
        emitted_last > 0) {
      capped_bytes = true;
      continue;
    }
    body << formatted;
    emitted_bytes += formatted.size();
    if (emitted_first == 0) {
      emitted_first = line_no;
    }
    emitted_last = line_no;
  }

  std::ostringstream out;
  if (emitted_last == 0) {
    out << rel << " (total lines: " << line_no << ", requested " << start_line
        << ".." << end_line << " is empty)\n";
  } else {
    out << rel << " (lines " << emitted_first << ".." << emitted_last << " of "
        << line_no << ")\n"
        << body.str();
    if (emitted_last < line_no || capped_bytes) {
      out << "[more lines follow; call read_file with start_line="
          << (emitted_last + 1) << "]\n";
    }
  }
  std::string summary = rel;
  if (has_range && emitted_last > 0) {
    summary += ":" + std::to_string(emitted_first) + "-" +
               std::to_string(emitted_last);
  }
  return {out.str(), false, std::move(summary), "", /*persist_node=*/true};
}

ToolOutput HandleWriteFile(const nlohmann::json& args, const ToolContext& ctx) {
  const std::string raw_path =
      (args.contains("path") && args["path"].is_string())
          ? args["path"].get<std::string>()
          : std::string{};
  if (!args.contains("content") || !args["content"].is_string()) {
    return detail::FileError("missing required parameter: content", raw_path);
  }
  const std::string content = args["content"].get<std::string>();
  if (content.size() > kMaxWriteBytes) {
    return detail::FileError("content exceeds 2 MB write limit", raw_path);
  }
  if (content.find('\0') != std::string::npos) {
    return detail::FileError(
        "content contains NUL byte; binary writes are unsupported", raw_path);
  }

  fs::path abs;
  std::string rel;
  std::string err;
  if (!detail::ResolveWorkspacePath(ctx.workspace_dir, raw_path,
                                    /*must_exist=*/false, abs, rel, err)) {
    return detail::FileError(err, raw_path);
  }

  std::error_code ec;
  const bool existed = fs::exists(abs, ec);
  std::string previous;
  if (existed) {
    if (!ReadFileBounded(abs, kMaxEditFileBytes, previous, err)) {
      return detail::FileError(err + ": " + rel, rel);
    }
    if (detail::LooksBinary(previous)) {
      return detail::FileError("refusing to overwrite binary file: " + rel,
                               rel);
    }
  } else if (!abs.parent_path().empty()) {
    fs::create_directories(abs.parent_path(), ec);
    if (ec) {
      return detail::FileError(
          "failed to create parent directories: " + ec.message(), rel);
    }
  }

  const auto saved = org::WriteFileAtomicSimple(abs, content);
  if (saved.status != org::SaveStatus::Ok) {
    return detail::FileError("write failed: " + saved.error, rel);
  }
  std::string cp_id;
  if (!ctx.session_path.empty()) {
    if (const auto cp = util::SaveFileCheckpoint(ctx.session_path, rel, existed,
                                                 previous, content)) {
      cp_id = *cp;
    }
  }

  const util::DiffResult diff =
      util::MakeUnifiedDiff(rel, previous, content, !existed);
  const std::string summary =
      rel + (existed ? "" : " (new)") + util::DiffStatsSuffix(diff);
  return {diff.text, false, summary, "diff", /*persist_node=*/true,
          std::move(cp_id)};
}

ToolOutput HandleEditFile(const nlohmann::json& args, const ToolContext& ctx) {
  const std::string raw_path =
      (args.contains("path") && args["path"].is_string())
          ? args["path"].get<std::string>()
          : std::string{};
  if (!args.contains("old_string") || !args["old_string"].is_string() ||
      args["old_string"].get_ref<const std::string&>().empty()) {
    return detail::FileError("missing required non-empty parameter: old_string",
                             raw_path);
  }
  if (!args.contains("new_string") || !args["new_string"].is_string()) {
    return detail::FileError("missing required parameter: new_string",
                             raw_path);
  }
  const std::string& old_str = args["old_string"].get_ref<const std::string&>();
  const std::string& new_str = args["new_string"].get_ref<const std::string&>();
  if (old_str.find('\0') != std::string::npos ||
      new_str.find('\0') != std::string::npos) {
    return detail::FileError("NUL bytes are unsupported in edit_file",
                             raw_path);
  }
  const bool replace_all =
      args.contains("replace_all") && args["replace_all"].is_boolean() &&
      args["replace_all"].get<bool>();

  fs::path abs;
  std::string rel;
  std::string err;
  if (!detail::ResolveWorkspacePath(ctx.workspace_dir, raw_path,
                                    /*must_exist=*/true, abs, rel, err)) {
    return detail::FileError(err, raw_path);
  }

  std::string original;
  if (!ReadFileBounded(abs, kMaxEditFileBytes, original, err)) {
    return detail::FileError(err + ": " + rel, rel);
  }
  if (detail::LooksBinary(original)) {
    return detail::FileError("cannot edit binary file: " + rel, rel);
  }

  size_t count = 0;
  size_t pos = 0;
  while ((pos = original.find(old_str, pos)) != std::string::npos) {
    ++count;
    pos += old_str.size();
  }
  if (count == 0) {
    return detail::FileError("old_string not found in " + rel, rel);
  }
  if (count > 1 && !replace_all) {
    return detail::FileError("old_string matches " + std::to_string(count) +
                                 " locations in " + rel +
                                 "; provide more context or set replace_all=true",
                             rel);
  }

  std::string updated;
  updated.reserve(original.size());
  pos = 0;
  while (true) {
    const size_t hit = original.find(old_str, pos);
    if (hit == std::string::npos) {
      updated.append(original, pos, std::string::npos);
      break;
    }
    updated.append(original, pos, hit - pos);
    updated.append(new_str);
    pos = hit + old_str.size();
    if (!replace_all) {
      updated.append(original, pos, std::string::npos);
      break;
    }
  }

  if (updated.size() > kMaxEditFileBytes) {
    return detail::FileError("edited file exceeds 4 MB limit", rel);
  }
  const auto saved = org::WriteFileAtomicSimple(abs, updated);
  if (saved.status != org::SaveStatus::Ok) {
    return detail::FileError("write failed: " + saved.error, rel);
  }
  std::string cp_id;
  if (!ctx.session_path.empty()) {
    if (const auto cp = util::SaveFileCheckpoint(ctx.session_path, rel, true,
                                                 original, updated)) {
      cp_id = *cp;
    }
  }

  const util::DiffResult diff =
      util::MakeUnifiedDiff(rel, original, updated, false);
  return {diff.text, false, rel + util::DiffStatsSuffix(diff), "diff",
          /*persist_node=*/true, std::move(cp_id)};
}

}  // namespace

namespace detail {

bool ResolveWorkspacePath(const fs::path& workspace_dir,
                          std::string_view raw_path,
                          bool must_exist,
                          fs::path& out_abs,
                          std::string& out_rel,
                          std::string& out_err) {
  if (workspace_dir.empty()) {
    out_err = "workspace directory is not set";
    return false;
  }
  if (raw_path.empty()) {
    out_err = "missing required parameter: path";
    return false;
  }
  if (raw_path.find('\0') != std::string_view::npos) {
    out_err = "invalid NUL byte in path";
    return false;
  }

  std::error_code ec;
  const fs::path canon_root = fs::canonical(workspace_dir, ec);
  if (ec || !fs::is_directory(canon_root, ec)) {
    out_err = "workspace directory is unavailable";
    return false;
  }

  fs::path input(raw_path);
  fs::path combined = input.is_absolute() ? input : (canon_root / input);
  combined = combined.lexically_normal();

  // Walk upward to the nearest existing path component so symlinks cannot
  // escape the workspace boundary even when creating new nested files.
  fs::path existing = combined;
  std::vector<fs::path> missing_tail;
  while (!fs::exists(existing, ec) && !fs::is_symlink(existing, ec)) {
    const fs::path parent = existing.parent_path();
    if (parent.empty() || parent == existing) {
      out_err = "cannot resolve parent directory for path";
      return false;
    }
    missing_tail.push_back(existing.filename());
    existing = parent;
  }

  if (must_exist && !missing_tail.empty()) {
    out_err = "file not found: " + std::string(raw_path);
    return false;
  }

  fs::path resolved = fs::canonical(existing, ec);
  if (ec) {
    out_err = must_exist ? ("file not found: " + std::string(raw_path))
                         : ("cannot resolve path: " + ec.message());
    return false;
  }
  for (auto it = missing_tail.rbegin(); it != missing_tail.rend(); ++it) {
    if (*it == "..") {
      out_err = "path escapes workspace root: " + std::string(raw_path);
      return false;
    }
    if (!it->empty() && *it != ".") {
      resolved /= *it;
    }
  }

  if (!IsPathWithinRoot(canon_root, resolved)) {
    out_err = "path escapes workspace root: " + std::string(raw_path);
    return false;
  }

  const fs::path rel = resolved.lexically_relative(canon_root);
  out_abs = std::move(resolved);
  out_rel = rel.empty() ? "." : rel.generic_string();
  return true;
}

bool LooksBinary(std::string_view data) noexcept {
  const size_t n = std::min(data.size(), kBinaryProbeBytes);
  return data.substr(0, n).find('\0') != std::string_view::npos;
}

bool IsCancelled(const ToolContext& ctx) noexcept {
  return ctx.is_cancelled && ctx.is_cancelled();
}

ToolOutput FileError(std::string msg, std::string summary) {
  return {std::move(msg), true, std::move(summary), "", /*persist_node=*/true};
}

std::string TruncateWithEllipsis(std::string_view s, size_t max_bytes) {
  if (s.size() <= max_bytes) {
    return std::string(s);
  }
  return util::TruncateUtf8Prefix(s, max_bytes) + "…";
}

}  // namespace detail

void RegisterFileTools(ToolRegistry& registry) {
  registry.Register(
      ToolSpec{
          .name = "read_file",
          .description =
              "Read a UTF-8 text file inside the workspace directory with "
              "1-based line numbers (at most 400 lines per call).",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"path",
                 {{"type", "string"},
                  {"description", "Relative or absolute path within workspace."}}},
                {"start_line",
                 {{"type", "integer"},
                  {"description", "1-based inclusive start line (default 1)."}}},
                {"end_line",
                 {{"type", "integer"},
                  {"description", "1-based inclusive end line."}}}}},
              {"required", nlohmann::json::array({"path"})},
          },
      },
      HandleReadFile);

  registry.Register(
      ToolSpec{
          .name = "write_file",
          .description =
              "Create or overwrite a text file inside the workspace directory "
              "atomically and return a unified diff.",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"path",
                 {{"type", "string"},
                  {"description", "Relative or absolute path within workspace."}}},
                {"content",
                 {{"type", "string"},
                  {"description", "Full replacement file text."}}}}},
              {"required", nlohmann::json::array({"path", "content"})},
          },
          .requires_approval = true,
      },
      HandleWriteFile);

  registry.Register(
      ToolSpec{
          .name = "edit_file",
          .description =
              "Replace exact text in an existing text file inside the workspace "
              "directory atomically and return a unified diff.",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"path",
                 {{"type", "string"},
                  {"description", "Relative or absolute path within workspace."}}},
                {"old_string",
                 {{"type", "string"},
                  {"description", "Exact existing text to replace."}}},
                {"new_string",
                 {{"type", "string"},
                  {"description", "Replacement text."}}},
                {"replace_all",
                 {{"type", "boolean"},
                  {"description", "Replace every match (default false)."}}}}},
              {"required",
               nlohmann::json::array({"path", "old_string", "new_string"})},
          },
          .requires_approval = true,
      },
      HandleEditFile);

  detail::RegisterSearchTools(registry);
  detail::RegisterShellTools(registry);
}

}  // namespace orgness::llm
