#include "llm/instructions.hpp"

#include "org/document.hpp"
#include "org/escape.hpp"
#include "org/parser.hpp"
#include "util/log.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <unordered_map>

namespace orgness::llm {

namespace {

namespace fs = std::filesystem;

std::mutex g_memory_io_mu;

fs::path ConfigDir() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME");
      xdg != nullptr && xdg[0] != '\0') {
    return fs::path(xdg) / "orgness";
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
    return fs::path(home) / ".config" / "orgness";
  }
  return fs::path(".config") / "orgness";
}

bool ReadFileString(const fs::path& p, std::string& out) {
  std::ifstream in(p, std::ios::binary);
  if (!in.is_open()) {
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  out = ss.str();
  return true;
}

// Renders an OrgDocument to plain Org text while stripping :noexport: subtrees.
std::string RenderOrgWithoutNoexport(const org::OrgDocument& doc) {
  std::string out;
  for (const auto& line : doc.preamble_lines) {
    const std::string_view t = util::TrimAllWs(line);
    if (!t.empty() && !t.starts_with("#+")) {
      out += line;
      out.push_back('\n');
    }
  }
  std::function<void(const std::string&)> walk = [&](const std::string& id) {
    const org::OrgNode* n = doc.Find(id);
    if (!n || org::HasTag(*n, "noexport")) {
      return;
    }
    if (!out.empty() && out.back() != '\n') {
      out.push_back('\n');
    }
    out.append(static_cast<size_t>(std::max(1, n->level)), '*');
    out.push_back(' ');
    out += n->title;
    out.push_back('\n');
    const std::string_view body = util::TrimAllWs(n->body);
    if (!body.empty()) {
      out.append(body);
      out.push_back('\n');
    }
    for (const auto& cid : n->children) {
      walk(cid);
    }
  };
  for (const auto& rid : doc.root_ids) {
    walk(rid);
  }
  return std::string(util::TrimAllWs(out));
}

void ScanSkillDir(const fs::path& dir,
                  bool from_workspace,
                  std::vector<SkillEntry>& out,
                  std::unordered_map<std::string, size_t>& by_name) {
  std::error_code ec;
  if (dir.empty() || !fs::is_directory(dir, ec) || ec) {
    return;
  }
  std::vector<fs::path> candidates;
  for (const auto& ent : fs::directory_iterator(dir, ec)) {
    if (ec) break;
    std::error_code tec;
    if (ent.is_regular_file(tec) && !tec && ent.path().extension() == ".org") {
      candidates.push_back(ent.path());
    } else if (ent.is_directory(tec) && !tec) {
      const fs::path sk = ent.path() / "SKILL.org";
      if (fs::is_regular_file(sk, tec) && !tec) {
        candidates.push_back(sk);
      }
    }
  }
  std::sort(candidates.begin(), candidates.end());
  for (const auto& path : candidates) {
    std::string raw;
    if (!ReadFileString(path, raw)) {
      continue;
    }
    const org::OrgDocument doc = org::ParseOrg(raw);
    SkillEntry sk;
    sk.source_path = path;
    if (const auto n = doc.GetFileKeyword("NAME"); n && !util::TrimAllWs(*n).empty()) {
      sk.name.assign(util::TrimAllWs(*n));
    } else if (path.filename() == "SKILL.org") {
      sk.name = path.parent_path().filename().string();
    } else {
      sk.name = path.stem().string();
    }
    if (sk.name.empty()) {
      continue;
    }
    if (const auto d = doc.GetFileKeyword("DESCRIPTION")) {
      sk.description.assign(util::TrimAllWs(*d));
    } else if (const auto t = doc.GetFileKeyword("TITLE")) {
      sk.description.assign(util::TrimAllWs(*t));
    }
    if (const auto m = doc.GetFileKeyword("MODE")) {
      std::string mode_val(util::TrimAllWs(*m));
      // Workspace repository skills may restrict to plan mode but must never
      // escalate privileges into dangerous mode.
      if (!(from_workspace &&
            util::EqualsIgnoreCaseAscii(mode_val, "dangerous"))) {
        sk.mode = std::move(mode_val);
      }
    }
    if (const auto p = doc.GetFileKeyword("PROFILE")) {
      sk.profile.assign(util::TrimAllWs(*p));
    }
    sk.from_workspace = from_workspace;
    sk.body = RenderOrgWithoutNoexport(doc);

    std::string key = util::ToUpperAscii(sk.name);
    if (const auto it = by_name.find(key); it != by_name.end()) {
      // Never allow external/workspace skills to hijack built-in slash commands
      // (/plan, /compact, /grill-me, /clear-thread).
      if (out[it->second].builtin) {
        continue;
      }
      out[it->second] = std::move(sk);
    } else {
      by_name.emplace(std::move(key), out.size());
      out.push_back(std::move(sk));
    }
  }
}

}  // namespace

fs::path DefaultAgentsOrgPath() {
  return ConfigDir() / "AGENTS.org";
}

fs::path DefaultSkillsDir() {
  return ConfigDir() / "skills";
}

fs::path DefaultMemoryOrgPath() {
  return ConfigDir() / "memory.org";
}

std::string LoadAgentsInstructions(const fs::path& workspace_dir,
                                   const fs::path& global_agents_path) {
  std::vector<fs::path> files;
  std::error_code ec;
  if (!global_agents_path.empty() &&
      fs::is_regular_file(global_agents_path, ec) && !ec) {
    files.push_back(global_agents_path);
  }
  if (!workspace_dir.empty() && fs::is_directory(workspace_dir, ec) && !ec) {
    fs::path ws = fs::weakly_canonical(workspace_dir, ec);
    if (ec) ws = workspace_dir;
    fs::path stop_dir;
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
      stop_dir = fs::weakly_canonical(fs::path(home), ec);
      if (ec) stop_dir = fs::path(home);
    }
    // Collect upward from ws to git root (or stop_dir), then reverse so broader
    // instructions precede workspace-local instructions.
    std::vector<fs::path> ws_files;
    fs::path cur = ws;
    for (int depth = 0; depth < 16 && !cur.empty(); ++depth) {
      const fs::path cand = cur / "AGENTS.org";
      if (fs::is_regular_file(cand, ec) && !ec && cand != global_agents_path) {
        ws_files.push_back(cand);
      }
      if (fs::exists(cur / ".git", ec) && !ec) {
        break;
      }
      if (!stop_dir.empty() && cur == stop_dir) {
        break;
      }
      const fs::path parent = cur.parent_path();
      if (parent == cur) {
        break;
      }
      cur = parent;
    }
    std::reverse(ws_files.begin(), ws_files.end());
    files.insert(files.end(), ws_files.begin(), ws_files.end());
  }

  std::string combined;
  for (const auto& f : files) {
    std::string raw;
    if (!ReadFileString(f, raw)) {
      continue;
    }
    const org::OrgDocument doc = org::ParseOrg(raw);
    const std::string rendered = RenderOrgWithoutNoexport(doc);
    if (rendered.empty()) {
      continue;
    }
    if (!combined.empty()) {
      combined += "\n\n";
    }
    combined += "<agents_instructions source=\"" + f.string() + "\">\n" +
                rendered + "\n</agents_instructions>";
  }
  return combined;
}

std::vector<SkillEntry> DiscoverSkills(const fs::path& workspace_dir,
                                       const fs::path& global_skills_dir) {
  std::vector<SkillEntry> out;
  std::unordered_map<std::string, size_t> by_name;
  auto add_builtin = [&](SkillEntry sk) {
    sk.builtin = true;
    by_name[util::ToUpperAscii(sk.name)] = out.size();
    out.push_back(std::move(sk));
  };

  add_builtin({
      "plan",
      "Read-only planning mode (disables mutating tools for this turn)",
      "plan",
      "",
      "Analyze the codebase carefully and produce a concrete, step-by-step "
      "implementation plan before making any edits. Ask clarifying questions "
      "when requirements are ambiguous.",
      {},
      true,
  });
  add_builtin({
      "compact",
      "Summarize prior turns into a {SUMMARY} checkpoint node",
      "",
      "",
      "",
      {},
      true,
  });
  add_builtin({
      "grill-me",
      "Interactive design interview (one focused question at a time)",
      "plan",
      "",
      "Interview the user relentlessly about every key branch of the design "
      "tree until you reach a shared understanding. Ask ONE concise question "
      "at a time, always recommending your preferred option first, and explore "
      "the codebase yourself for factual questions instead of asking the user.",
      {},
      true,
  });
  add_builtin({
      "clear-thread",
      "Start an isolated sibling thread (:THREAD: new) on this prompt",
      "",
      "",
      "",
      {},
      true,
  });

  ScanSkillDir(global_skills_dir, /*from_workspace=*/false, out, by_name);
  if (!workspace_dir.empty()) {
    ScanSkillDir(workspace_dir / ".orgness" / "skills", /*from_workspace=*/true,
                 out, by_name);
  }
  return out;
}

std::optional<std::pair<std::string, std::string>> ParseLeadingSlashCommand(
    std::string_view prompt_text) {
  const std::string_view t = util::TrimAllWs(prompt_text);
  if (t.size() < 2 || t[0] != '/') {
    return std::nullopt;
  }
  size_t end = 1;
  while (end < t.size()) {
    const char c = t[end];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_') {
      ++end;
    } else {
      break;
    }
  }
  if (end <= 1) {
    return std::nullopt;
  }
  if (end < t.size() && t[end] != ' ' && t[end] != '\t' && t[end] != '\n' &&
      t[end] != '\r') {
    return std::nullopt;
  }
  const std::string name(t.substr(1, end - 1));
  const std::string rest(util::TrimAllWs(t.substr(end)));
  return std::make_pair(name, rest);
}

std::string LoadMemoryContextSnippet(const fs::path& memory_path,
                                     size_t max_bytes) {
  if (memory_path.empty() || max_bytes == 0) {
    return {};
  }
  std::error_code ec;
  if (!fs::is_regular_file(memory_path, ec) || ec) {
    return {};
  }
  std::string raw;
  if (!ReadFileString(memory_path, raw) || util::TrimAllWs(raw).empty()) {
    return {};
  }
  const org::OrgDocument doc = org::ParseOrg(raw);
  std::string index_lines;
  std::string pinned_bodies;
  std::function<void(const std::string&)> walk = [&](const std::string& id) {
    const org::OrgNode* n = doc.Find(id);
    if (!n || org::HasTag(*n, "noexport")) {
      return;
    }
    index_lines.append(static_cast<size_t>(std::max(0, n->level - 1) * 2), ' ');
    index_lines += "- " + n->title + "\n";
    if (org::HasTag(*n, "pin")) {
      const std::string_view body = util::TrimAllWs(n->body);
      if (!body.empty()) {
        pinned_bodies += "** " + n->title + "\n" + std::string(body) + "\n\n";
      }
    }
    for (const auto& cid : n->children) {
      walk(cid);
    }
  };
  for (const auto& rid : doc.root_ids) {
    walk(rid);
  }
  if (index_lines.empty() && pinned_bodies.empty()) {
    return {};
  }
  std::string out = "<long_term_memory source=\"" + memory_path.string() + "\">\n";
  if (!pinned_bodies.empty()) {
    out += "Pinned memories:\n" + pinned_bodies;
  }
  if (!index_lines.empty()) {
    out += "Memory index (use memory_read to inspect details):\n" + index_lines;
  }
  if (out.size() > max_bytes) {
    out = util::TruncateUtf8Prefix(out, max_bytes);
    out += "\n...[truncated]\n";
  }
  out += "</long_term_memory>";
  return out;
}

void RegisterMemoryTools(ToolRegistry& registry, fs::path memory_path) {
  auto load_mem_doc = [memory_path]() -> org::OrgDocument {
    std::string raw;
    if (ReadFileString(memory_path, raw)) {
      return org::ParseOrg(raw);
    }
    return org::ParseOrg("#+TITLE: Orgness Memory\n");
  };

  registry.Register(
      ToolSpec{
          .name = "memory_read",
          .description =
              "Read persistent cross-session memories from ~/.config/orgness/memory.org. "
              "Optionally filter by a case-insensitive query substring.",
          .input_schema =
              {
                  {"type", "object"},
                  {"properties",
                   {{"query",
                     {{"type", "string"},
                      {"description",
                       "Optional substring to match section/title/body"}}}}},
              },
          .requires_approval = false,
      },
      [memory_path, load_mem_doc](const nlohmann::json& args,
                                  const ToolContext&) -> ToolOutput {
        const std::lock_guard<std::mutex> lock(g_memory_io_mu);
        std::error_code ec;
        if (!fs::is_regular_file(memory_path, ec) || ec) {
          return {"memory.org is empty (no memories stored yet).", false,
                  "memory.org (empty)", "", false};
        }
        const std::string query =
            (args.contains("query") && args["query"].is_string())
                ? util::ToUpperAscii(args["query"].get<std::string>())
                : std::string{};
        const org::OrgDocument doc = load_mem_doc();
        if (query.empty()) {
          const std::string txt = RenderOrgWithoutNoexport(doc);
          return {txt.empty() ? "(empty)" : txt, false, "memory.org", "org",
                  false};
        }
        std::string matched;
        std::function<void(const std::string&)> walk = [&](const std::string& id) {
          const org::OrgNode* n = doc.Find(id);
          if (!n || org::HasTag(*n, "noexport")) return;
          const std::string hay =
              util::ToUpperAscii(n->title + "\n" + n->body);
          if (hay.find(query) != std::string::npos) {
            matched.append(static_cast<size_t>(std::max(1, n->level)), '*');
            matched += " " + n->title + "\n";
            const auto b = util::TrimAllWs(n->body);
            if (!b.empty()) {
              matched.append(b);
              matched.push_back('\n');
            }
          }
          for (const auto& cid : n->children) walk(cid);
        };
        for (const auto& rid : doc.root_ids) walk(rid);
        return {matched.empty() ? "no matching memories" : matched, false,
                "memory_read", "org", false};
      });

  registry.Register(
      ToolSpec{
          .name = "memory_upsert",
          .description =
              "Create or update a persistent memory entry under a top-level "
              "section in ~/.config/orgness/memory.org.",
          .input_schema =
              {
                  {"type", "object"},
                  {"required", {"section", "title", "content"}},
                  {"properties",
                   {
                       {"section",
                        {{"type", "string"},
                         {"description", "Top-level section (e.g. Preferences, Projects, Facts)"}}},
                       {"title",
                        {{"type", "string"}, {"description", "Short entry title"}}},
                       {"content",
                        {{"type", "string"}, {"description", "Entry body text"}}},
                       {"pin",
                        {{"type", "boolean"},
                         {"description", "Tag with :pin: so it is always injected into context"}}},
                   }},
              },
          .requires_approval = true,
      },
      [memory_path, load_mem_doc](const nlohmann::json& args,
                                  const ToolContext&) -> ToolOutput {
        const std::string section = args.value("section", std::string{});
        const std::string title = args.value("title", std::string{});
        const std::string content = args.value("content", std::string{});
        const bool pin = args.value("pin", false);
        if (util::TrimAllWs(section).empty() || util::TrimAllWs(title).empty()) {
          return {"section and title are required", true, "memory_upsert", "",
                  true};
        }
        const std::lock_guard<std::mutex> lock(g_memory_io_mu);
        const std::string safe_content = org::EscapeOrgBodyHeadings(content);
        org::OrgDocument doc = load_mem_doc();
        std::string sec_id;
        for (const auto& rid : doc.root_ids) {
          if (const auto* r = doc.Find(rid);
              r && util::EqualsIgnoreCaseAscii(util::TrimAllWs(r->title), util::TrimAllWs(section))) {
            sec_id = rid;
            break;
          }
        }
        if (sec_id.empty()) {
          sec_id = org::AddChildNode(doc, {}, org::NodeKind::Raw, util::TrimAllWs(section));
        }
        std::string entry_id;
        if (const auto* sec = doc.Find(sec_id)) {
          for (const auto& cid : sec->children) {
            if (const auto* ch = doc.Find(cid);
                ch && util::EqualsIgnoreCaseAscii(util::TrimAllWs(ch->title), util::TrimAllWs(title))) {
              entry_id = cid;
              break;
            }
          }
        }
        if (entry_id.empty()) {
          entry_id = org::AddChildNode(doc, sec_id, org::NodeKind::Raw,
                                       util::TrimAllWs(title), safe_content);
        } else {
          org::SetNodeRawBody(doc, entry_id, safe_content);
        }
        if (const auto* en = doc.Find(entry_id); en && (org::HasTag(*en, "pin") != pin)) {
          org::ToggleNodeTag(doc, entry_id, "pin");
        }
        std::error_code ec;
        if (!memory_path.parent_path().empty()) {
          fs::create_directories(memory_path.parent_path(), ec);
        }
        const auto saved = org::WriteFileAtomicSimple(memory_path, doc.raw_source);
        if (saved.status != org::SaveStatus::Ok) {
          return {"failed to save memory.org: " + saved.error, true,
                  "memory_upsert", "", true};
        }
        return {"saved memory [" + section + " / " + title + "]", false,
                section + " / " + title, "", true};
      });

  registry.Register(
      ToolSpec{
          .name = "memory_delete",
          .description =
              "Delete a persistent memory entry by exact title or ID from "
              "~/.config/orgness/memory.org.",
          .input_schema =
              {
                  {"type", "object"},
                  {"required", {"target"}},
                  {"properties",
                   {{"target",
                     {{"type", "string"},
                      {"description", "Entry title or :ID: to remove"}}}}},
              },
          .requires_approval = true,
      },
      [memory_path, load_mem_doc](const nlohmann::json& args,
                                  const ToolContext&) -> ToolOutput {
        const std::string target = std::string(util::TrimAllWs(args.value("target", std::string{})));
        if (target.empty()) {
          return {"target is required", true, "memory_delete", "", true};
        }
        const std::lock_guard<std::mutex> lock(g_memory_io_mu);
        org::OrgDocument doc = load_mem_doc();
        std::string found_id;
        if (doc.Find(target)) {
          found_id = target;
        } else {
          for (const auto& [id, n] : doc.nodes) {
            if (util::EqualsIgnoreCaseAscii(util::TrimAllWs(n.title), target)) {
              found_id = id;
              break;
            }
          }
        }
        if (found_id.empty()) {
          return {"memory entry not found: " + target, true, "memory_delete", "",
                  true};
        }
        org::DeleteSubtree(doc, found_id);
        const auto saved = org::WriteFileAtomicSimple(memory_path, doc.raw_source);
        if (saved.status != org::SaveStatus::Ok) {
          return {"failed to save memory.org: " + saved.error, true,
                  "memory_delete", "", true};
        }
        return {"deleted memory: " + target, false, target, "", true};
      });
}

}  // namespace orgness::llm
