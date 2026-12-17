#include "ui/session_manager.hpp"

#include "org/document.hpp"
#include "org/parser.hpp"
#include "util/atomic_fs.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace orgness::ui {

namespace {

namespace fs = std::filesystem;
constexpr size_t kMaxRecentSessions = 50;

std::string CurrentIsoTimestamp() {
  const std::time_t now = std::time(nullptr);
  std::tm tm_val{};
  localtime_r(&now, &tm_val);
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_val);
  return std::string(buf);
}

std::string CurrentDateSlug() {
  const std::time_t now = std::time(nullptr);
  std::tm tm_val{};
  localtime_r(&now, &tm_val);
  char buf[16];
  std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm_val);
  return std::string(buf);
}

std::string ExpandLeadingTilde(std::string_view raw) {
  return util::ExpandTilde(raw).string();
}

std::string CanonicalKey(const fs::path& p) {
  std::error_code ec;
  const fs::path c = fs::weakly_canonical(p, ec);
  return (ec ? p.lexically_normal() : c).generic_string();
}

std::string ReadTitleFromOrgFile(const fs::path& path) {
  std::ifstream in(path);
  if (!in) {
    return path.stem().string();
  }
  std::string line;
  for (int i = 0; i < 20 && std::getline(in, line); ++i) {
    if (util::StartsWithIgnoreCaseAscii(line, "#+TITLE:")) {
      const std::string_view v = util::TrimAllWs(std::string_view(line).substr(8));
      if (!v.empty()) {
        return std::string(v);
      }
    }
  }
  return path.stem().string();
}

std::string SlugifyTitle(std::string_view title) {
  std::string out;
  bool last_dash = false;
  for (unsigned char c : title) {
    if (std::isalnum(c)) {
      out.push_back(static_cast<char>(std::tolower(c)));
      last_dash = false;
    } else if (!out.empty() && !last_dash && out.size() < 40) {
      out.push_back('-');
      last_dash = true;
    }
    if (out.size() >= 40) {
      break;
    }
  }
  while (!out.empty() && out.back() == '-') {
    out.pop_back();
  }
  if (out.empty()) {
    out = "session";
  }
  return out;
}

std::string MakeSnippet(std::string_view text, size_t match_pos,
                        size_t max_chars = 90) {
  size_t line_start = text.rfind('\n', match_pos);
  line_start = (line_start == std::string_view::npos) ? 0 : line_start + 1;
  size_t line_end = text.find('\n', match_pos);
  if (line_end == std::string_view::npos) {
    line_end = text.size();
  }
  std::string_view line = text.substr(line_start, line_end - line_start);
  while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
    line.remove_prefix(1);
  }
  while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
    line.remove_suffix(1);
  }
  if (line.size() <= max_chars) {
    return std::string(line);
  }
  size_t cut = max_chars;
  while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) {
    --cut;
  }
  return std::string(line.substr(0, cut)) + "…";
}

}  // namespace

fs::path DefaultRecentSessionsPath() {
  if (const char* xdg = std::getenv("XDG_STATE_HOME");
      xdg != nullptr && xdg[0] != '\0') {
    return fs::path(xdg) / "orgness" / "recent.org";
  }
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return fs::path(home) / ".local" / "state" / "orgness" / "recent.org";
  }
  return {};
}

fs::path DefaultTemplatesDir() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME");
      xdg != nullptr && xdg[0] != '\0') {
    return fs::path(xdg) / "orgness" / "templates";
  }
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return fs::path(home) / ".config" / "orgness" / "templates";
  }
  return {};
}

fs::path ResolveSessionsDir(const llm::GlobalConfig& cfg) {
  if (const auto raw = cfg.GetDefault("SESSIONS_DIR"); raw && !raw->empty()) {
    return fs::path(ExpandLeadingTilde(*raw));
  }
  return {};
}

std::vector<RecentSessionEntry> LoadRecentSessions(const fs::path& recent_path,
                                                   bool include_missing) {
  std::vector<RecentSessionEntry> out;
  if (recent_path.empty()) {
    return out;
  }
  std::error_code ec;
  if (!fs::exists(recent_path, ec) || ec) {
    return out;
  }
  const auto parsed = org::ParseOrgFile(recent_path);
  if (!parsed.document.has_value()) {
    return out;
  }
  const auto& doc = *parsed.document;
  for (const auto& rid : doc.root_ids) {
    const org::OrgNode* n = doc.Find(rid);
    if (!n) continue;
    const auto pprop = org::GetProperty(*n, "PATH");
    if (!pprop || pprop->empty()) continue;
    fs::path p(*pprop);
    if (!include_missing) {
      std::error_code ex_ec;
      if (!fs::exists(p, ex_ec) || ex_ec) {
        continue;
      }
    }
    RecentSessionEntry e;
    e.path = std::move(p);
    e.title = n->title.empty() ? e.path.stem().string() : n->title;
    if (const auto c = org::GetProperty(*n, "CWD")) {
      e.cwd = std::string(*c);
    }
    if (const auto lo = org::GetProperty(*n, "LAST_OPENED")) {
      e.last_opened = std::string(*lo);
    }
    out.push_back(std::move(e));
  }
  return out;
}

bool RecordRecentSession(const fs::path& session_path,
                         std::string_view title,
                         std::string_view cwd,
                         const fs::path& recent_path) {
  if (session_path.empty() || recent_path.empty()) {
    return false;
  }
  std::error_code ec;
  const fs::path abs_path = fs::weakly_canonical(session_path, ec);
  const fs::path norm_path = ec ? session_path.lexically_normal() : abs_path;
  const std::string norm_key = CanonicalKey(norm_path);

  auto entries = LoadRecentSessions(recent_path, /*include_missing=*/true);
  entries.erase(std::remove_if(entries.begin(), entries.end(),
                               [&](const RecentSessionEntry& e) {
                                 return CanonicalKey(e.path) == norm_key;
                               }),
                entries.end());

  RecentSessionEntry fresh;
  fresh.path = norm_path;
  fresh.title = title.empty() ? norm_path.stem().string() : std::string(title);
  fresh.cwd = std::string(cwd);
  fresh.last_opened = CurrentIsoTimestamp();
  entries.insert(entries.begin(), std::move(fresh));
  if (entries.size() > kMaxRecentSessions) {
    entries.resize(kMaxRecentSessions);
  }

  std::ostringstream ss;
  ss << "#+TITLE: Orgness Recent Sessions\n\n";
  for (const auto& e : entries) {
    std::string clean_title = e.title;
    for (char& ch : clean_title) {
      if (ch == '\n' || ch == '\r') ch = ' ';
    }
    ss << "* " << (clean_title.empty() ? e.path.stem().string() : clean_title)
       << "\n:PROPERTIES:\n"
       << ":PATH: " << e.path.string() << "\n";
    if (!e.cwd.empty()) {
      ss << ":CWD: " << e.cwd << "\n";
    }
    if (!e.last_opened.empty()) {
      ss << ":LAST_OPENED: " << e.last_opened << "\n";
    }
    ss << ":END:\n";
  }

  if (const auto parent = recent_path.parent_path(); !parent.empty()) {
    std::error_code mk_ec;
    fs::create_directories(parent, mk_ec);
  }
  const auto res = org::WriteFileAtomicSimple(recent_path, ss.str());
  return res.status == org::SaveStatus::Ok;
}

std::vector<RecentSessionEntry> ListAllSessions(const fs::path& sessions_dir,
                                                const fs::path& recent_path) {
  std::vector<RecentSessionEntry> out =
      LoadRecentSessions(recent_path, /*include_missing=*/false);
  std::unordered_set<std::string> seen;
  for (const auto& e : out) {
    seen.insert(CanonicalKey(e.path));
  }
  if (!sessions_dir.empty()) {
    std::error_code ec;
    if (fs::is_directory(sessions_dir, ec) && !ec) {
      std::vector<fs::path> discovered;
      auto scan_dir = [&](const fs::path& dir, int depth, auto&& self) -> void {
        std::error_code it_ec;
        for (const auto& entry : fs::directory_iterator(
                 dir, fs::directory_options::skip_permission_denied, it_ec)) {
          const std::string fname = entry.path().filename().string();
          if (fname.empty() || fname.front() == '.' ||
              fname.ends_with(".artifacts")) {
            continue;
          }
          std::error_code st_ec;
          if (entry.is_regular_file(st_ec) && entry.path().extension() == ".org") {
            discovered.push_back(entry.path());
          } else if (depth < 1 && entry.is_directory(st_ec)) {
            self(entry.path(), depth + 1, self);
          }
        }
      };
      scan_dir(sessions_dir, 0, scan_dir);
      std::sort(discovered.begin(), discovered.end());
      for (const auto& p : discovered) {
        const std::string key = CanonicalKey(p);
        if (!seen.insert(key).second) {
          continue;
        }
        RecentSessionEntry e;
        e.path = p;
        e.title = ReadTitleFromOrgFile(p);
        out.push_back(std::move(e));
      }
    }
  }
  return out;
}

std::vector<SessionTemplate> DiscoverSessionTemplates(
    const fs::path& templates_dir) {
  std::vector<SessionTemplate> out;
  {
    SessionTemplate blank;
    blank.name = "blank";
    blank.description = "Clean session with SYSTEM and USER headings";
    blank.content =
        "#+TITLE: {{TITLE}}\n"
        "#+CREATED: {{DATE}}\n"
        "#+CWD: {{CWD}}\n"
        "\n"
        "* SYSTEM\n"
        "Be concise, precise, and prefer minimal well-tested changes.\n"
        "\n"
        "* USER\n";
    out.push_back(std::move(blank));
  }

  if (templates_dir.empty()) {
    return out;
  }
  std::error_code ec;
  if (!fs::is_directory(templates_dir, ec) || ec) {
    return out;
  }
  std::vector<fs::path> files;
  for (const auto& entry : fs::directory_iterator(
           templates_dir, fs::directory_options::skip_permission_denied, ec)) {
    std::error_code st_ec;
    if (entry.is_regular_file(st_ec) && entry.path().extension() == ".org") {
      files.push_back(entry.path());
    }
  }
  std::sort(files.begin(), files.end());
  for (const auto& p : files) {
    std::ifstream in(p);
    if (!in) continue;
    std::string content((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    SessionTemplate tpl;
    tpl.name = p.stem().string();
    tpl.description = ReadTitleFromOrgFile(p);
    tpl.path = p;
    tpl.content = std::move(content);
    out.push_back(std::move(tpl));
  }
  return out;
}

std::string ExpandSessionTemplate(std::string_view content,
                                  std::string_view title,
                                  std::string_view cwd,
                                  std::string_view date_str) {
  std::string out(content);
  auto replace_all = [&](std::string_view needle, std::string_view val) {
    size_t pos = 0;
    while ((pos = out.find(needle, pos)) != std::string::npos) {
      out.replace(pos, needle.size(), val);
      pos += val.size();
    }
  };
  replace_all("{{TITLE}}", title);
  replace_all("{{CWD}}", cwd);
  replace_all("{{DATE}}", date_str);
  return out;
}

bool CreateSessionFromTemplate(const SessionTemplate& tpl,
                               const fs::path& dest_dir,
                               std::string_view title,
                               std::string_view cwd,
                               std::string_view default_profile,
                               fs::path& out_path,
                               std::string* error_out) {
  out_path.clear();
  if (dest_dir.empty()) {
    if (error_out) *error_out = "destination directory is empty";
    return false;
  }
  std::error_code ec;
  fs::create_directories(dest_dir, ec);
  if (ec) {
    if (error_out) *error_out = ec.message();
    return false;
  }
  const std::string clean_title =
      title.empty() ? (tpl.name + " session") : std::string(title);
  const std::string date_slug = CurrentDateSlug();
  const std::string base = date_slug + "-" + SlugifyTitle(clean_title);

  fs::path candidate = dest_dir / (base + ".org");
  for (int suffix = 2; fs::exists(candidate, ec) && suffix < 1000; ++suffix) {
    candidate = dest_dir / (base + "-" + std::to_string(suffix) + ".org");
  }

  std::string expanded =
      ExpandSessionTemplate(tpl.content, clean_title, cwd, CurrentIsoTimestamp());
  if (!default_profile.empty() &&
      expanded.find("#+PROFILE:") == std::string::npos &&
      expanded.find("#+profile:") == std::string::npos) {
    expanded = "#+PROFILE: " + std::string(default_profile) + "\n" + expanded;
  }

  const auto saved = org::WriteFileAtomicSimple(candidate, expanded);
  if (saved.status != org::SaveStatus::Ok) {
    if (error_out) *error_out = saved.error;
    return false;
  }
  out_path = candidate;
  return true;
}

std::vector<CrossSessionHit> SearchAcrossSessions(
    std::string_view query,
    const std::vector<fs::path>& session_files,
    size_t max_hits) {
  std::vector<CrossSessionHit> hits;
  if (query.empty() || max_hits == 0) {
    return hits;
  }
  const std::string needle = util::FoldCaseUtf8(query);
  if (needle.empty()) {
    return hits;
  }

  std::unordered_set<std::string> visited_files;
  for (const auto& p : session_files) {
    if (hits.size() >= max_hits) {
      break;
    }
    if (!visited_files.insert(CanonicalKey(p)).second) {
      continue;
    }
    const auto parsed = org::ParseOrgFile(p);
    if (!parsed.document.has_value()) {
      continue;
    }
    const auto& doc = *parsed.document;
    const std::string file_title =
        std::string(doc.GetFileKeyword("TITLE").value_or(p.stem().string()));

    // Traverse in document order via root_ids DFS.
    std::vector<std::string> stack;
    for (auto it = doc.root_ids.rbegin(); it != doc.root_ids.rend(); ++it) {
      stack.push_back(*it);
    }
    std::unordered_set<std::string> seen_nodes;
    while (!stack.empty() && hits.size() < max_hits) {
      const std::string nid = std::move(stack.back());
      stack.pop_back();
      if (!seen_nodes.insert(nid).second) continue;
      const org::OrgNode* n = doc.Find(nid);
      if (!n) continue;
      for (auto it = n->children.rbegin(); it != n->children.rend(); ++it) {
        stack.push_back(*it);
      }

      const std::string low_title = util::FoldCaseUtf8(n->title);
      const size_t tpos = low_title.find(needle);
      if (tpos != std::string::npos) {
        hits.push_back(CrossSessionHit{
            p, file_title, n->id, n->title,
            MakeSnippet(n->title, std::min(tpos, n->title.size()))});
        continue;
      }
      const std::string low_body = util::FoldCaseUtf8(n->body);
      const size_t bpos = low_body.find(needle);
      if (bpos != std::string::npos) {
        // Approximate byte offset in original body (same length for ASCII/Cyrillic).
        const size_t raw_pos = std::min(bpos, n->body.size());
        hits.push_back(CrossSessionHit{
            p, file_title, n->id,
            n->title.empty() ? std::string(org::NodeKindLabel(n->kind))
                             : n->title,
            MakeSnippet(n->body, raw_pos)});
      }
    }
  }
  return hits;
}

}  // namespace orgness::ui
