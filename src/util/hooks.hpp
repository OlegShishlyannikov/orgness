#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace orgness::llm {
struct GlobalConfig;
}  // namespace orgness::llm

namespace orgness::util {

struct HookSpec {
  std::string name;
  std::string event;  // pre_tool | post_tool | on_finish | on_approval | on_schedule
  std::string command;
  bool async = false;
  int timeout_sec = 10;
};

struct HookOutcome {
  bool blocked = false;  // True when a synchronous pre_tool hook exits with status 2.
  std::string message;
};

// Parses a single hook entry from raw Org properties (no dependency on orgness_llm).
[[nodiscard]] std::optional<HookSpec> ParseHookSpec(
    std::string_view name,
    const std::vector<std::pair<std::string, std::string>>& properties);

// Implemented in orgness_llm (src/llm/hooks_config.cpp) to keep orgness_util acyclic.
[[nodiscard]] std::vector<HookSpec> ParseHooksFromConfig(
    const llm::GlobalConfig& cfg);

// Runs all hooks matching `event`. Passes `payload.dump()` on stdin, strips
// sensitive API-key/token env vars, and exposes safe ORGNESS_* metadata vars.
HookOutcome RunHooks(
    const std::vector<HookSpec>& hooks,
    std::string_view event,
    const nlohmann::json& payload,
    const std::vector<std::pair<std::string, std::string>>& extra_env = {},
    const std::function<bool()>& is_cancelled = {},
    bool force_async = false);

}  // namespace orgness::util
