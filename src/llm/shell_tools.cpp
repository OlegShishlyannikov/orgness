#include "llm/file_tools_internal.hpp"

#include "llm/bg_process.hpp"
#include "llm/sandbox.hpp"
#include "util/subprocess.hpp"

#include <algorithm>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace orgness::llm::detail {

namespace {

namespace fs = std::filesystem;

constexpr int kDefaultCommandTimeoutSec = 30;
constexpr int kMaxCommandTimeoutSec = 120;
constexpr size_t kMaxCommandOutputBytes = 64 * 1024;
constexpr int kDefaultSecretTimeoutSec = 15;
constexpr int kMaxSecretTimeoutSec = 60;
constexpr std::string_view kRedactedSecretMarker = "*****";

std::string SummarizeShellCommand(std::string_view command) {
  std::string one_line(command);
  for (char& c : one_line) {
    if (c == '\n' || c == '\r' || c == '\t') {
      c = ' ';
    }
  }
  return TruncateWithEllipsis(one_line, 60);
}

ToolOutput HandleRunCommand(const nlohmann::json& args,
                            const ToolContext& ctx) {
  if (!args.contains("command") || !args["command"].is_string() ||
      args["command"].get_ref<const std::string&>().empty()) {
    return FileError("missing required non-empty parameter: command", "");
  }
  const std::string command = args["command"].get<std::string>();
  const std::string summary = SummarizeShellCommand(command);
  if (command.find('\0') != std::string::npos) {
    return FileError("invalid NUL byte in command", summary);
  }
  if (ctx.workspace_dir.empty()) {
    return FileError("workspace directory is not set", summary);
  }
  std::error_code ec;
  const fs::path canon_root = fs::canonical(ctx.workspace_dir, ec);
  if (ec || !fs::is_directory(canon_root, ec)) {
    return FileError("workspace directory is unavailable", summary);
  }
  const bool background =
      args.contains("background") && args["background"].is_boolean() &&
      args["background"].get<bool>();
  if (background) {
    if (!ctx.bg_processes) {
      return FileError("background process manager is unavailable", summary);
    }
    std::string bg_err;
    const std::string bg_id =
        ctx.bg_processes->Start(canon_root, command, ctx.sandbox_mode, &bg_err);
    if (bg_id.empty()) {
      return FileError(bg_err.empty() ? "failed to start background process"
                                      : bg_err,
                       summary);
    }
    BgProcessInfo info;
    (void)ctx.bg_processes->GetStatus(bg_id, info);
    std::ostringstream res;
    res << "started background process id=" << bg_id << " pid=" << info.pid
        << "\nUse bg_output(id=\"" << bg_id << "\") to inspect output or "
        << "bg_stop(id=\"" << bg_id << "\") to terminate.\n";
    return {res.str(), false, summary + " [" + bg_id + "]", "",
            /*persist_node=*/true};
  }

  const int timeout_sec =
      (args.contains("timeout_sec") && args["timeout_sec"].is_number_integer())
          ? std::clamp(args["timeout_sec"].get<int>(), 1, kMaxCommandTimeoutSec)
          : kDefaultCommandTimeoutSec;

  const SandboxMode sb_mode = ParseSandboxMode(ctx.sandbox_mode);
  std::vector<std::string> exec_argv;
  if (sb_mode != SandboxMode::None) {
    fs::path bwrap_bin;
    if (!IsBubblewrapAvailable(&bwrap_bin)) {
      return FileError(
          "SANDBOX=" + ctx.sandbox_mode +
              " requested, but bubblewrap (bwrap) was not found",
          summary);
    }
    exec_argv = BuildBwrapArgv(sb_mode, canon_root, command, bwrap_bin);
  } else {
    exec_argv = {"/bin/sh", "-c", command};
  }
  util::SubprocessSpec spec;
  spec.argv = std::move(exec_argv);
  spec.cwd = canon_root;
  spec.strip_sensitive_env = true;
  spec.timeout_ms = timeout_sec * 1000;
  spec.max_stdout_bytes = kMaxCommandOutputBytes;
  spec.merge_stderr_to_stdout = true;
  spec.is_cancelled = ctx.is_cancelled;
  spec.on_stdout_chunk = ctx.on_progress;

  const auto sub = util::RunSubprocess(spec);
  if (!sub.has_value()) {
    return FileError(sub.error(), summary);
  }

  std::ostringstream res;
  bool is_error = false;
  if (sub->cancelled) {
    res << "[cancelled]\n";
    is_error = true;
  } else if (sub->timed_out) {
    res << "[timed out after " << timeout_sec << "s]\n";
    is_error = true;
  } else if (sub->term_signal > 0) {
    res << "killed by signal: " << sub->term_signal << "\n";
    is_error = true;
  } else {
    res << "exit_code: " << sub->exit_code << "\n";
    is_error = (sub->exit_code != 0);
  }
  if (!sub->stdout_data.empty()) {
    res << sub->stdout_data;
    if (sub->stdout_data.back() != '\n') {
      res << '\n';
    }
  }
  if (sub->stdout_truncated) {
    res << "[output truncated at 64 KB]\n";
  }
  return {res.str(), is_error, summary, "", /*persist_node=*/true};
}

ToolOutput HandleReadSecret(const nlohmann::json& args,
                            const ToolContext& ctx) {
  auto secret_result = [](std::string text, bool is_error,
                          std::string summary) {
    return ToolOutput{std::move(text), is_error, std::move(summary), "",
                      /*persist_node=*/true, "",
                      std::string(kRedactedSecretMarker)};
  };

  if (!args.contains("command") || !args["command"].is_string() ||
      args["command"].get_ref<const std::string&>().empty()) {
    return secret_result("missing required non-empty parameter: command", true,
                         "");
  }
  const std::string command = args["command"].get<std::string>();
  const std::string summary = SummarizeShellCommand(command);
  if (command.find('\0') != std::string::npos) {
    return secret_result("invalid NUL byte in command", true, summary);
  }

  const int timeout_sec =
      (args.contains("timeout_sec") && args["timeout_sec"].is_number_integer())
          ? std::clamp(args["timeout_sec"].get<int>(), 1, kMaxSecretTimeoutSec)
          : kDefaultSecretTimeoutSec;

  util::SubprocessSpec spec;
  spec.shell_command = command;
  if (!ctx.workspace_dir.empty()) {
    std::error_code ec;
    if (fs::is_directory(ctx.workspace_dir, ec) && !ec) {
      spec.cwd = ctx.workspace_dir;
    }
  }
  spec.timeout_ms = timeout_sec * 1000;
  spec.max_stdout_bytes = kMaxCommandOutputBytes;
  spec.max_stderr_bytes = 8192;
  spec.merge_stderr_to_stdout = false;
  spec.is_cancelled = ctx.is_cancelled;

  const auto sub = util::RunSubprocess(spec);
  if (!sub.has_value()) {
    return secret_result("failed to execute secret command: " + sub.error(),
                         true, summary);
  }
  if (sub->cancelled) {
    return secret_result("[cancelled]", true, summary);
  }
  if (sub->timed_out) {
    return secret_result(
        "[timed out after " + std::to_string(timeout_sec) + "s]", true,
        summary);
  }
  if (sub->exit_code != 0) {
    std::string msg = "exit_code: " + std::to_string(sub->exit_code);
    if (!sub->stderr_data.empty()) {
      msg += "\n" + sub->stderr_data;
    }
    return secret_result(std::move(msg), true, summary);
  }
  std::string value = sub->stdout_data;
  while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) {
    value.pop_back();
  }
  return secret_result(std::move(value), false, summary);
}

}  // namespace

void RegisterShellTools(ToolRegistry& registry) {
  registry.Register(
      ToolSpec{
          .name = "run_command",
          .description =
              "Execute a shell command via /bin/sh -c inside the workspace "
              "directory (stdout and stderr merged, capped at 64 KB).",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"command",
                 {{"type", "string"},
                  {"description", "Shell command string to run."}}},
                {"timeout_sec",
                 {{"type", "integer"},
                  {"description", "Timeout in seconds 1..120 (default 30)."}}},
                {"background",
                 {{"type", "boolean"},
                  {"description",
                   "Start detached in the background and return a process id "
                   "(inspect with bg_output, stop with bg_stop)."}}}}},
              {"required", nlohmann::json::array({"command"})},
          },
          .requires_approval = true,
      },
      HandleRunCommand);

  registry.Register(
      ToolSpec{
          .name = "read_secret",
          .description =
              "Read a secret (password, API key, token) via a shell command "
              "such as 'pass show <entry>' or 'printenv <VAR>'. Returns the "
              "secret to you for this turn only while masking the .org tool "
              "log as ***** (and scrubbing the secret from subsequent tool "
              "logs in this turn). Always use read_secret instead of "
              "run_command when reading secrets, and never echo secrets in "
              "your final response.",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"command",
                 {{"type", "string"},
                  {"description",
                   "Shell command that prints the secret to stdout (e.g. "
                   "'pass show api/deepseek' or 'printenv API_KEY')."}}},
                {"timeout_sec",
                 {{"type", "integer"},
                  {"description",
                   "Timeout in seconds 1..60 (default 15)."}}}}},
              {"required", nlohmann::json::array({"command"})},
          },
          .requires_approval = true,
      },
      HandleReadSecret);
}

}  // namespace orgness::llm::detail
