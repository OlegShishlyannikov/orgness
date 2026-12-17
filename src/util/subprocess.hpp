#pragma once

#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace orgness::util {

struct SubprocessSpec {
  // If `argv` is non-empty, executes directly via execvpe without a shell.
  // Otherwise executes `/bin/sh -c <shell_command>`.
  std::vector<std::string> argv;
  std::string shell_command;
  std::filesystem::path cwd;
  std::string stdin_data;
  std::vector<std::pair<std::string, std::string>> env_overrides;
  bool strip_sensitive_env = false;
  int timeout_ms = 30000;  // <= 0 disables timeout.
  size_t max_stdout_bytes = 16 * 1024 * 1024;
  size_t max_stderr_bytes = 16 * 1024 * 1024;
  bool merge_stderr_to_stdout = false;
  bool kill_on_output_limit = false;
  bool detached_async = false;  // Double-fork detached process (no zombie).
  std::function<bool()> is_cancelled;
  std::function<void(std::string_view)> on_stdout_chunk;
};

struct SubprocessResult {
  int exit_code = -1;
  int term_signal = 0;
  std::string stdout_data;
  std::string stderr_data;
  bool stdout_truncated = false;
  bool stderr_truncated = false;
  bool timed_out = false;
  bool cancelled = false;
};

// Returns true if an environment variable name looks like an API key, token,
// secret, password, or cloud credential that untrusted subprocesses should not
// inherit.
[[nodiscard]] bool IsSensitiveEnvKey(std::string_view key) noexcept;

// Copies the current process environment into `KEY=VALUE` strings, optionally
// stripping sensitive keys and applying key/value overrides. Call strictly
// before fork() so the child performs zero heap allocations.
[[nodiscard]] std::vector<std::string> BuildFilteredEnv(
    bool strip_sensitive,
    const std::vector<std::pair<std::string, std::string>>& overrides = {});

// Executes a subprocess safely in a multithreaded POSIX process:
// - uses pipe2(O_CLOEXEC) to avoid leaking pipe FDs across concurrent forks;
// - builds argv/envp before fork() (no setenv/malloc after fork());
// - resets SIGPIPE to SIG_DFL in child so shell pipelines terminate normally;
// - multiplexes non-blocking stdin + stdout + stderr in a single poll() loop
//   under a unified deadline (no 64 KiB pipe deadlocks).
[[nodiscard]] std::expected<SubprocessResult, std::string> RunSubprocess(
    const SubprocessSpec& spec,
    int* exec_errno_out = nullptr);

}  // namespace orgness::util
