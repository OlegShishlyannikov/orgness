#include "llm/global_config.hpp"

#include "org/document.hpp"
#include "org/parser.hpp"
#include "util/log.hpp"
#include "util/text.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>

namespace orgness::llm {

namespace {

std::optional<std::string_view> LookupKv(
    const std::vector<std::pair<std::string, std::string>>& kvs,
    std::string_view key) {
  for (auto it = kvs.rbegin(); it != kvs.rend(); ++it) {
    if (util::EqualsIgnoreCaseAscii(it->first, key)) {
      const std::string_view trimmed = util::TrimAllWs(it->second);
      if (!trimmed.empty()) {
        return trimmed;
      }
      return std::nullopt;
    }
  }
  return std::nullopt;
}

void CollectBodyLines(std::string_view body, std::vector<std::string>& out) {
  size_t pos = 0;
  while (pos < body.size()) {
    const size_t nl = body.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? body.size() : nl;
    const std::string_view line = util::TrimAllWs(body.substr(pos, end - pos));
    if (!line.empty() && !line.starts_with('#')) {
      out.emplace_back(line);
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
}

void CollectChildEntries(const org::OrgDocument& doc,
                         const org::OrgNode& section,
                         std::vector<ConfigEntry>& out) {
  for (const auto& cid : section.children) {
    const org::OrgNode* child = doc.Find(cid);
    if (!child || org::HasTag(*child, "noexport")) {
      continue;
    }
    const std::string_view name = util::TrimAllWs(child->title);
    if (name.empty()) {
      continue;
    }
    ConfigEntry entry;
    entry.name.assign(name);
    entry.properties = child->properties;
    entry.body = child->body;
    out.push_back(std::move(entry));
  }
}

}  // namespace

std::optional<std::string_view> ConfigEntry::Get(std::string_view key) const {
  return LookupKv(properties, key);
}

std::optional<std::string_view> GlobalConfig::GetDefault(
    std::string_view key) const {
  return LookupKv(defaults, key);
}

std::optional<std::string_view> GlobalConfig::GetWebSearchProp(
    std::string_view key) const {
  return LookupKv(web_search_props, key);
}

const ConfigEntry* GlobalConfig::FindProfile(std::string_view name) const {
  const std::string_view target = util::TrimAllWs(name);
  if (target.empty()) {
    return nullptr;
  }
  for (const auto& p : profiles) {
    if (util::EqualsIgnoreCaseAscii(p.name, target)) {
      return &p;
    }
  }
  return nullptr;
}

std::filesystem::path DefaultGlobalConfigPath() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME");
      xdg != nullptr && xdg[0] != '\0') {
    return std::filesystem::path(xdg) / "orgness" / "config.org";
  }
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return std::filesystem::path(home) / ".config" / "orgness" / "config.org";
  }
  return std::filesystem::path(".config") / "orgness" / "config.org";
}

GlobalConfig ParseGlobalConfig(std::string_view org_source,
                               const std::filesystem::path& source_path) {
  GlobalConfig cfg;
  cfg.source_path = source_path;
  cfg.loaded = true;
  const org::OrgDocument doc = org::ParseOrg(org_source);
  cfg.defaults = doc.file_keywords;

  for (const auto& rid : doc.root_ids) {
    const org::OrgNode* root = doc.Find(rid);
    if (!root || org::HasTag(*root, "noexport")) {
      continue;
    }
    const std::string_view title = util::TrimAllWs(root->title);
    if (util::EqualsIgnoreCaseAscii(title, "Profiles")) {
      CollectChildEntries(doc, *root, cfg.profiles);
    } else if (util::EqualsIgnoreCaseAscii(title, "Permissions")) {
      CollectBodyLines(root->body, cfg.permission_lines);
      for (const auto& cid : root->children) {
        if (const org::OrgNode* child = doc.Find(cid);
            child && !org::HasTag(*child, "noexport")) {
          CollectBodyLines(child->body, cfg.permission_lines);
        }
      }
    } else if (util::EqualsIgnoreCaseAscii(title, "WebSearch")) {
      cfg.web_search_props = root->properties;
    } else if (util::EqualsIgnoreCaseAscii(title, "Hooks")) {
      CollectChildEntries(doc, *root, cfg.hooks);
    } else if (util::EqualsIgnoreCaseAscii(title, "MCP")) {
      CollectChildEntries(doc, *root, cfg.mcp_servers);
    }
  }
  return cfg;
}

GlobalConfig LoadGlobalConfig(const std::filesystem::path& path) {
  GlobalConfig empty;
  empty.source_path = path;
  if (path.empty()) {
    return empty;
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return empty;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    util::Log().warn("config.org unreadable path='{}'", path.string());
    return empty;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ParseGlobalConfig(ss.str(), path);
}

GlobalConfigCache::GlobalConfigCache(std::filesystem::path path)
    : path_(std::move(path)) {
  cached_.source_path = path_;
}

GlobalConfig GlobalConfigCache::Get() {
  const std::lock_guard<std::mutex> lock(mu_);
  std::error_code ec;
  const bool exists = !path_.empty() && std::filesystem::is_regular_file(path_, ec) && !ec;
  std::filesystem::file_time_type mtime{};
  uintmax_t fsize = 0;
  if (exists) {
    mtime = std::filesystem::last_write_time(path_, ec);
    if (ec) {
      mtime = {};
      ec.clear();
    }
    fsize = std::filesystem::file_size(path_, ec);
    if (ec) {
      fsize = 0;
      ec.clear();
    }
  }
  if (initialized_ && exists == existed_ &&
      (!exists || (mtime == mtime_ && fsize == file_size_))) {
    return cached_;
  }
  initialized_ = true;
  existed_ = exists;
  mtime_ = mtime;
  file_size_ = fsize;
  if (!exists) {
    cached_ = GlobalConfig{};
    cached_.source_path = path_;
  } else {
    cached_ = LoadGlobalConfig(path_);
    util::Log().debug("global config reloaded path='{}' profiles={} hooks={} mcp={}",
                      path_.string(), cached_.profiles.size(),
                      cached_.hooks.size(), cached_.mcp_servers.size());
  }
  return cached_;
}

void GlobalConfigCache::Invalidate() {
  const std::lock_guard<std::mutex> lock(mu_);
  initialized_ = false;
}

}  // namespace orgness::llm
