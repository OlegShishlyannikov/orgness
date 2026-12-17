#include "llm/file_tools_internal.hpp"

#include "llm/policy.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace orgness::llm::detail {

namespace {

namespace fs = std::filesystem;

constexpr int kDefaultListDepth = 2;
constexpr int kMaxListDepth = 6;
constexpr int kDefaultListEntries = 200;
constexpr int kMaxListEntries = 500;
constexpr size_t kMaxGrepFileBytes = 2 * 1024 * 1024;
constexpr size_t kMaxGrepOutputBytes = 32 * 1024;
constexpr size_t kMaxGrepLineBytes = 400;
constexpr int kDefaultGrepMatches = 100;
constexpr int kMaxGrepMatches = 200;

bool GlobMatch(std::string_view pat, std::string_view text) {
  size_t pi = 0;
  size_t ti = 0;
  size_t star_p = std::string_view::npos;
  size_t star_t = 0;
  while (ti < text.size()) {
    if (pi < pat.size() && (pat[pi] == '?' || pat[pi] == text[ti])) {
      ++pi;
      ++ti;
    } else if (pi < pat.size() && pat[pi] == '*') {
      star_p = pi++;
      star_t = ti;
    } else if (star_p != std::string_view::npos) {
      pi = star_p + 1;
      ti = ++star_t;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == '*') {
    ++pi;
  }
  return pi == pat.size();
}

std::vector<fs::directory_entry> ReadSortedEntries(const fs::path& dir) {
  std::vector<fs::directory_entry> entries;
  std::error_code it_ec;
  for (const auto& entry : fs::directory_iterator(
           dir, fs::directory_options::skip_permission_denied, it_ec)) {
    if (entry.path().filename().generic_string() == ".git") {
      continue;
    }
    entries.push_back(entry);
  }
  std::sort(entries.begin(), entries.end(),
            [](const fs::directory_entry& a, const fs::directory_entry& b) {
              return a.path().filename().generic_string() <
                     b.path().filename().generic_string();
            });
  return entries;
}

ToolOutput HandleListDir(const nlohmann::json& args, const ToolContext& ctx) {
  const std::string raw_path =
      (args.contains("path") && args["path"].is_string() &&
       !args["path"].get_ref<const std::string&>().empty())
          ? args["path"].get<std::string>()
          : std::string(".");
  const int max_depth =
      (args.contains("max_depth") && args["max_depth"].is_number_integer())
          ? std::clamp(args["max_depth"].get<int>(), 1, kMaxListDepth)
          : kDefaultListDepth;
  const int max_entries =
      (args.contains("max_entries") && args["max_entries"].is_number_integer())
          ? std::clamp(args["max_entries"].get<int>(), 1, kMaxListEntries)
          : kDefaultListEntries;

  fs::path abs;
  std::string rel;
  std::string err;
  if (!ResolveWorkspacePath(ctx.workspace_dir, raw_path, /*must_exist=*/true,
                            abs, rel, err)) {
    return FileError(err, raw_path);
  }
  std::error_code ec;
  if (!fs::is_directory(abs, ec)) {
    return FileError("path is not a directory: " + rel, rel);
  }

  std::vector<std::string> lines;
  bool truncated = false;
  bool cancelled = false;
  auto walk = [&](this auto&& self, const fs::path& dir,
                  const std::string& prefix, int depth) -> void {
    if (truncated || cancelled) {
      return;
    }
    if (IsCancelled(ctx)) {
      cancelled = true;
      return;
    }
    for (const auto& entry : ReadSortedEntries(dir)) {
      if (static_cast<int>(lines.size()) >= max_entries) {
        truncated = true;
        return;
      }
      std::error_code st_ec;
      const bool is_sym = entry.is_symlink(st_ec);
      const bool is_dir = !is_sym && entry.is_directory(st_ec);
      const std::string name = entry.path().filename().generic_string();
      const std::string item = prefix.empty() ? name : (prefix + "/" + name);
      lines.push_back(is_dir ? (item + "/") : (is_sym ? (item + "@") : item));
      if (is_dir && depth < max_depth) {
        self(entry.path(), item, depth + 1);
      }
    }
  };

  walk(abs, "", 1);
  if (cancelled) {
    return FileError("cancelled", rel);
  }
  std::ostringstream out;
  out << rel << "/ (" << lines.size() << " entries"
      << (truncated ? ", truncated" : "") << ")\n";
  for (const auto& l : lines) {
    out << l << '\n';
  }
  return {out.str(), false, rel, "", /*persist_node=*/true};
}

ToolOutput HandleGrep(const nlohmann::json& args, const ToolContext& ctx) {
  if (!args.contains("pattern") || !args["pattern"].is_string() ||
      args["pattern"].get_ref<const std::string&>().empty()) {
    return FileError("missing required non-empty parameter: pattern", "");
  }
  const std::string pattern = args["pattern"].get<std::string>();
  const std::string raw_path =
      (args.contains("path") && args["path"].is_string() &&
       !args["path"].get_ref<const std::string&>().empty())
          ? args["path"].get<std::string>()
          : std::string(".");
  const std::string glob =
      (args.contains("glob") && args["glob"].is_string())
          ? args["glob"].get<std::string>()
          : std::string{};
  const bool fixed = args.contains("fixed_strings") &&
                     args["fixed_strings"].is_boolean() &&
                     args["fixed_strings"].get<bool>();
  const bool icase = args.contains("case_insensitive") &&
                     args["case_insensitive"].is_boolean() &&
                     args["case_insensitive"].get<bool>();
  const int max_matches =
      (args.contains("max_matches") && args["max_matches"].is_number_integer())
          ? std::clamp(args["max_matches"].get<int>(), 1, kMaxGrepMatches)
          : kDefaultGrepMatches;

  std::string summary = TruncateWithEllipsis(pattern, 40);
  fs::path abs;
  std::string rel;
  std::string err;
  if (!ResolveWorkspacePath(ctx.workspace_dir, raw_path, /*must_exist=*/true,
                            abs, rel, err)) {
    return FileError(err, summary);
  }
  if (rel != ".") {
    summary += " in " + rel;
  }

  std::optional<std::regex> re;
  std::string needle_lower;
  if (fixed) {
    if (icase) {
      needle_lower = util::ToLowerAscii(pattern);
    }
  } else {
    constexpr size_t kMaxRegexPatternLen = 512;
    if (pattern.size() > kMaxRegexPatternLen) {
      return FileError("regex pattern exceeds maximum length (" +
                           std::to_string(kMaxRegexPatternLen) +
                           " bytes); use fixed_strings=true",
                       summary);
    }
    // Reject obvious catastrophic backtracking shapes (quantified groups that
    // contain inner quantifiers, e.g. `(a+)+`, `(.*)*`, `(a|aa)+`).
    {
      std::vector<bool> group_has_quant;
      bool in_class = false;
      bool escaped = false;
      bool nested_quant = false;
      for (size_t pi = 0; pi < pattern.size(); ++pi) {
        const char ch = pattern[pi];
        if (escaped) {
          escaped = false;
          continue;
        }
        if (ch == '\\') {
          escaped = true;
          continue;
        }
        if (in_class) {
          if (ch == ']') in_class = false;
          continue;
        }
        if (ch == '[') {
          in_class = true;
          continue;
        }
        if (ch == '(') {
          group_has_quant.push_back(false);
        } else if (ch == ')') {
          const bool had_inner = !group_has_quant.empty() && group_has_quant.back();
          if (!group_has_quant.empty()) group_has_quant.pop_back();
          const bool followed_by_quant =
              (pi + 1 < pattern.size()) &&
              (pattern[pi + 1] == '+' || pattern[pi + 1] == '*' ||
               pattern[pi + 1] == '{');
          if (had_inner && followed_by_quant) {
            nested_quant = true;
            break;
          }
          if ((had_inner || followed_by_quant) && !group_has_quant.empty()) {
            group_has_quant.back() = true;
          }
        } else if ((ch == '+' || ch == '*' || ch == '{') &&
                   !group_has_quant.empty()) {
          group_has_quant.back() = true;
        }
      }
      if (nested_quant) {
        return FileError(
            "regex pattern contains nested quantifiers (catastrophic "
            "backtracking risk); simplify the pattern or use fixed_strings=true",
            summary);
      }
    }
    try {
      auto flags = std::regex::ECMAScript;
      if (icase) {
        flags |= std::regex::icase;
      }
      re.emplace(pattern, flags);
    } catch (const std::regex_error& ex) {
      return FileError(std::string("invalid regex: ") + ex.what(), summary);
    }
  }

  std::error_code root_ec;
  const fs::path canon_root = fs::canonical(ctx.workspace_dir, root_ec);
  std::ostringstream out;
  int matches = 0;
  size_t out_bytes = 0;
  bool truncated = false;
  bool cancelled = false;

  auto line_matches = [&](std::string_view line) -> bool {
    if (fixed) {
      if (icase) {
        return util::ContainsIgnoreCaseAscii(line, needle_lower);
      }
      return line.find(pattern) != std::string_view::npos;
    }
    return std::regex_search(line.begin(), line.end(), *re);
  };

  auto search_file = [&](const fs::path& file_path) {
    if (truncated || cancelled) {
      return;
    }
    if (IsCancelled(ctx)) {
      cancelled = true;
      return;
    }
    if (PolicyEngine::IsHardDeniedPath(file_path)) {
      return;
    }
    const std::string file_rel =
        file_path.lexically_relative(canon_root).generic_string();
    const std::string file_name = file_path.filename().generic_string();
    if (!glob.empty() && !GlobMatch(glob, file_name) &&
        !GlobMatch(glob, file_rel)) {
      return;
    }
    std::error_code sz_ec;
    const auto sz = fs::file_size(file_path, sz_ec);
    if (sz_ec || sz > kMaxGrepFileBytes) {
      return;
    }
    std::ifstream in(file_path, std::ios::binary);
    if (!in) {
      return;
    }
    char probe[kBinaryProbeBytes];
    in.read(probe, sizeof(probe));
    if (LooksBinary(std::string_view(probe, static_cast<size_t>(in.gcount())))) {
      return;
    }
    in.clear();
    in.seekg(0);
    std::string line;
    int line_no = 0;
    while (std::getline(in, line)) {
      ++line_no;
      if ((line_no & 255) == 0 && IsCancelled(ctx)) {
        cancelled = true;
        return;
      }
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      if (!line_matches(line)) {
        continue;
      }
      const std::string formatted = file_rel + ":" + std::to_string(line_no) +
                                    ": " +
                                    TruncateWithEllipsis(line, kMaxGrepLineBytes) +
                                    "\n";
      if (matches >= max_matches ||
          (out_bytes + formatted.size() > kMaxGrepOutputBytes && matches > 0)) {
        truncated = true;
        return;
      }
      out << formatted;
      out_bytes += formatted.size();
      ++matches;
    }
  };

  if (fs::is_regular_file(abs, root_ec)) {
    search_file(abs);
  } else if (fs::is_directory(abs, root_ec)) {
    auto walk = [&](this auto&& self, const fs::path& dir) -> void {
      if (truncated || cancelled) {
        return;
      }
      if (IsCancelled(ctx)) {
        cancelled = true;
        return;
      }
      for (const auto& entry : ReadSortedEntries(dir)) {
        std::error_code st_ec;
        if (entry.is_symlink(st_ec)) {
          continue;
        }
        if (entry.is_directory(st_ec)) {
          self(entry.path());
        } else if (entry.is_regular_file(st_ec)) {
          search_file(entry.path());
        }
        if (truncated || cancelled) {
          return;
        }
      }
    };
    walk(abs);
  } else {
    return FileError("unsupported file type: " + rel, summary);
  }

  if (cancelled) {
    return FileError("cancelled", summary);
  }
  if (matches == 0) {
    return {"(no matches)\n", false, summary, "", /*persist_node=*/true};
  }
  std::string body = out.str();
  if (truncated) {
    body += "[results truncated at " + std::to_string(matches) + " matches]\n";
  }
  return {std::move(body), false,
          summary + " (" + std::to_string(matches) + ")", "",
          /*persist_node=*/true};
}

}  // namespace

void RegisterSearchTools(ToolRegistry& registry) {
  registry.Register(
      ToolSpec{
          .name = "list_dir",
          .description =
              "List files and subdirectories inside the workspace directory "
              "(skips .git, does not follow symlinks).",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"path",
                 {{"type", "string"},
                  {"description", "Directory path within workspace (default '.')."}}},
                {"max_depth",
                 {{"type", "integer"},
                  {"description", "Recursion depth 1..6 (default 2)."}}},
                {"max_entries",
                 {{"type", "integer"},
                  {"description", "Maximum entries 1..500 (default 200)."}}}}},
          },
      },
      HandleListDir);

  registry.Register(
      ToolSpec{
          .name = "grep",
          .description =
              "Search text files inside the workspace directory by ECMAScript "
              "regex or fixed substring and return matching file:line:text rows.",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"pattern",
                 {{"type", "string"},
                  {"description", "Non-empty regex or substring to match."}}},
                {"path",
                 {{"type", "string"},
                  {"description", "File or directory within workspace (default '.')."}}},
                {"glob",
                 {{"type", "string"},
                  {"description", "Optional wildcard filename/path filter (e.g. '*.cpp')."}}},
                {"fixed_strings",
                 {{"type", "boolean"},
                  {"description", "Match literal substring instead of regex."}}},
                {"case_insensitive",
                 {{"type", "boolean"},
                  {"description", "Case-insensitive ASCII match."}}},
                {"max_matches",
                 {{"type", "integer"},
                  {"description", "Maximum matching lines 1..200 (default 100)."}}}}},
              {"required", nlohmann::json::array({"pattern"})},
          },
      },
      HandleGrep);
}

}  // namespace orgness::llm::detail
