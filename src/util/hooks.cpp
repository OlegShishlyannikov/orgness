#include "util/hooks.hpp"

#include "util/log.hpp"
#include "util/reflect.hpp"
#include "util/subprocess.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <charconv>

namespace orgness::util {

namespace {

constexpr size_t kMaxHookOutputBytes = 4096;

std::string TrimHookOutput(std::string s) {
  while (!s.empty() &&
         (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
    s.pop_back();
  }
  return s;
}

}  // namespace

std::optional<HookSpec> ParseHookSpec(
    std::string_view name,
    const std::vector<std::pair<std::string, std::string>>& properties) {
  HookSpec spec = FromOrgProperties<HookSpec>(properties);
  spec.name = std::string(name);
  // Accept legacy :TIMEOUT: only when :TIMEOUT_SEC: was not explicitly set.
  bool has_timeout_sec = false;
  for (const auto& [k, v] : properties) {
    if (EqualsIgnoreCaseAscii(k, "TIMEOUT_SEC") && !TrimAllWs(v).empty()) {
      has_timeout_sec = true;
      break;
    }
  }
  if (!has_timeout_sec) {
    for (const auto& [k, v] : properties) {
      if (EqualsIgnoreCaseAscii(k, "TIMEOUT")) {
        const std::string_view t = TrimAllWs(v);
        int parsed = 0;
        const auto [ptr, ec] =
            std::from_chars(t.data(), t.data() + t.size(), parsed);
        if (ec == std::errc{} && ptr == t.data() + t.size() && parsed > 0) {
          spec.timeout_sec = parsed;
        }
        break;
      }
    }
  }
  if (spec.event.empty() || spec.command.empty()) {
    return std::nullopt;
  }
  spec.timeout_sec = std::clamp(spec.timeout_sec, 1, 60);
  return spec;
}

HookOutcome RunHooks(
    const std::vector<HookSpec>& hooks,
    std::string_view event,
    const nlohmann::json& payload,
    const std::vector<std::pair<std::string, std::string>>& extra_env,
    const std::function<bool()>& is_cancelled,
    bool force_async) {
  if (hooks.empty()) {
    return {};
  }
  const std::string json_str =
      payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  std::vector<std::pair<std::string, std::string>> env = extra_env;
  env.emplace_back("ORGNESS_EVENT", std::string(event));

  for (const auto& h : hooks) {
    if (is_cancelled && is_cancelled()) {
      break;
    }
    if (!EqualsIgnoreCaseAscii(h.event, event)) {
      continue;
    }
    const bool run_async = force_async || h.async;
    SubprocessSpec spec;
    spec.shell_command = h.command;
    spec.stdin_data = json_str;
    spec.env_overrides = env;
    spec.strip_sensitive_env = true;
    spec.timeout_ms = std::clamp(h.timeout_sec, 1, 60) * 1000;
    spec.max_stdout_bytes = kMaxHookOutputBytes;
    spec.merge_stderr_to_stdout = true;
    spec.detached_async = run_async;
    spec.is_cancelled = is_cancelled;

    const auto run = RunSubprocess(spec);
    if (run_async) {
      if (!run) {
        Log().warn("async hook '{}' failed to spawn: {}", h.name, run.error());
      }
      continue;
    }
    if (!run) {
      Log().warn("hook '{}' failed to execute: {}", h.name, run.error());
      continue;
    }
    if (run->cancelled) {
      break;
    }
    if (run->timed_out) {
      Log().warn("hook '{}' timed out after {}s", h.name, h.timeout_sec);
      continue;
    }
    HookOutcome res;
    if (run->exit_code == 2) {
      res.blocked = true;
      res.message = TrimHookOutput(run->stdout_data);
      if (res.message.empty()) {
        res.message = "blocked by hook '" + h.name + "'";
      }
      if (EqualsIgnoreCaseAscii(event, "pre_tool")) {
        return res;
      }
    } else if (run->exit_code != 0) {
      Log().warn("hook '{}' exited status={} msg='{}'", h.name, run->exit_code,
                 TrimHookOutput(run->stdout_data));
    }
  }
  return {};
}

}  // namespace orgness::util
