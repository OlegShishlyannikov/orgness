#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "llm/tools.hpp"

namespace orgness::llm {

struct SkillEntry {
  std::string name;
  std::string description;
  std::string mode;     // Optional override, e.g. "plan".
  std::string profile;  // Optional override profile name.
  std::string body;
  std::filesystem::path source_path;
  bool builtin = false;
  bool from_workspace = false;
};

std::filesystem::path DefaultAgentsOrgPath();
std::filesystem::path DefaultSkillsDir();
std::filesystem::path DefaultMemoryOrgPath();

// Loads ~/.config/orgness/AGENTS.org and project <dir>/AGENTS.org files along
// the workspace hierarchy, omitting :noexport: subtrees.
std::string LoadAgentsInstructions(
    const std::filesystem::path& workspace_dir,
    const std::filesystem::path& global_agents_path = DefaultAgentsOrgPath());

// Discovers built-in slash commands (/plan, /compact, /grill-me, /clear-thread)
// plus Org skills in ~/.config/orgness/skills/ and <workspace>/.orgness/skills/.
std::vector<SkillEntry> DiscoverSkills(
    const std::filesystem::path& workspace_dir,
    const std::filesystem::path& global_skills_dir = DefaultSkillsDir());

// If prompt starts with "/<name>", returns {name, remainder_text}.
std::optional<std::pair<std::string, std::string>> ParseLeadingSlashCommand(
    std::string_view prompt_text);

// Builds a bounded system-prompt memory block from memory.org (outline + :pin: bodies).
std::string LoadMemoryContextSnippet(
    const std::filesystem::path& memory_path = DefaultMemoryOrgPath(),
    size_t max_bytes = 4096);

// Registers memory_read, memory_upsert, and memory_delete tools operating on memory.org.
void RegisterMemoryTools(
    ToolRegistry& registry,
    std::filesystem::path memory_path = DefaultMemoryOrgPath());

}  // namespace orgness::llm
