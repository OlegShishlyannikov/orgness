#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "llm/config.hpp"
#include "llm/global_config.hpp"

namespace orgness::llm {

enum class PolicyEffect {
  Allow,
  Ask,
  Deny,
};

struct PolicyRule {
  PolicyEffect effect = PolicyEffect::Ask;
  std::string tool_glob;
  std::vector<std::string> arg_globs;
  bool exact_arg_match = false;
};

struct PolicyDecision {
  PolicyEffect effect = PolicyEffect::Ask;
  std::string reason;
  std::string suggested_pattern;
};

// Evaluates tool invocations against hard-coded secret path guards, Plan Mode,
// SCHEDULE_TOOLS mode, config.org * Permissions rules, and dynamic session rules.
class PolicyEngine {
 public:
  PolicyEngine() = default;
  explicit PolicyEngine(std::vector<PolicyRule> rules);

  static PolicyEngine FromGlobalConfig(const GlobalConfig& cfg);
  static std::vector<PolicyRule> ParsePermissionLines(
      const std::vector<std::string>& lines);

  // Suggests a safe narrow approval pattern for the "Always (...)" button.
  // For run_command returns e.g. "cmake --build *" when safe, otherwise the
  // exact command (or tool name for file tools).
  static std::string SuggestApprovalPattern(std::string_view tool_name,
                                            const nlohmann::json& args);

  // Returns true if the resolved path targets a built-in sensitive location
  // (~/.ssh, ~/.gnupg, ~/.password-store, or .env* secret files).
  static bool IsHardDeniedPath(const std::filesystem::path& path);

  PolicyDecision Evaluate(
      std::string_view tool_name,
      const nlohmann::json& args,
      bool tool_requires_approval,
      const std::filesystem::path& workspace_dir,
      bool plan_mode,
      ToolApprovalMode approval_mode,
      const std::vector<PolicyRule>& session_rules = {},
      std::optional<bool> tool_is_mutating = std::nullopt) const;

  const std::vector<PolicyRule>& Rules() const { return rules_; }

 private:
  std::vector<PolicyRule> rules_;
};

}  // namespace orgness::llm
