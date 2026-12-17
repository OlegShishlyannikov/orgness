#include "util/subprocess.hpp"

#include "util/text.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <system_error>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace orgness::util {

namespace {

std::once_flag g_sigpipe_once;

void EnsureParentIgnoresSigpipe() {
  std::call_once(g_sigpipe_once, [] { std::signal(SIGPIPE, SIG_IGN); });
}

void CloseFd(int& fd) noexcept {
  if (fd >= 0) {
    ::close(fd);
    fd = -1;
  }
}

void Dup2Inherit(int src, int dst) noexcept {
  if (src == dst) {
    // POSIX dup2(fd, fd) is a no-op and does NOT clear FD_CLOEXEC.
    (void)::fcntl(dst, F_SETFD, 0);
  } else {
    (void)::dup2(src, dst);
  }
}

bool SetNonBlocking(int fd) noexcept {
  const int fl = ::fcntl(fd, F_GETFL, 0);
  return fl >= 0 && ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

std::string ErrnoMessage(int err) {
  return std::error_code(err, std::generic_category()).message();
}

}  // namespace

bool IsSensitiveEnvKey(std::string_view key) noexcept {
  return ContainsIgnoreCaseAscii(key, "API_KEY") ||
         ContainsIgnoreCaseAscii(key, "APIKEY") ||
         ContainsIgnoreCaseAscii(key, "SECRET") ||
         ContainsIgnoreCaseAscii(key, "TOKEN") ||
         ContainsIgnoreCaseAscii(key, "PASSWORD") ||
         ContainsIgnoreCaseAscii(key, "PASSWD") ||
         ContainsIgnoreCaseAscii(key, "CREDENTIAL") ||
         ContainsIgnoreCaseAscii(key, "PRIVATE_KEY") ||
         ContainsIgnoreCaseAscii(key, "COOKIE") ||
         ContainsIgnoreCaseAscii(key, "BEARER") ||
         EqualsIgnoreCaseAscii(key, "KUBECONFIG") ||
         StartsWithIgnoreCaseAscii(key, "AWS_") ||
         StartsWithIgnoreCaseAscii(key, "AZURE_") ||
         StartsWithIgnoreCaseAscii(key, "GCP_") ||
         StartsWithIgnoreCaseAscii(key, "GOOGLE_API") ||
         StartsWithIgnoreCaseAscii(key, "GEMINI_") ||
         StartsWithIgnoreCaseAscii(key, "OPENAI_") ||
         StartsWithIgnoreCaseAscii(key, "ANTHROPIC_") ||
         StartsWithIgnoreCaseAscii(key, "DEEPSEEK_") ||
         StartsWithIgnoreCaseAscii(key, "OPENROUTER_") ||
         StartsWithIgnoreCaseAscii(key, "MISTRAL_") ||
         StartsWithIgnoreCaseAscii(key, "GROQ_") ||
         StartsWithIgnoreCaseAscii(key, "PERPLEXITY_") ||
         StartsWithIgnoreCaseAscii(key, "COHERE_") ||
         StartsWithIgnoreCaseAscii(key, "BRAVE_") ||
         StartsWithIgnoreCaseAscii(key, "GITHUB_") ||
         StartsWithIgnoreCaseAscii(key, "GITLAB_") ||
         StartsWithIgnoreCaseAscii(key, "DOCKER_AUTH") ||
         StartsWithIgnoreCaseAscii(key, "PYPI_") ||
         StartsWithIgnoreCaseAscii(key, "HUGGING_FACE");
}

std::vector<std::string> BuildFilteredEnv(
    bool strip_sensitive,
    const std::vector<std::pair<std::string, std::string>>& overrides) {
  std::vector<std::string> entries;
  auto upsert = [&](std::string_view k, std::string_view v) {
    std::string combined;
    combined.reserve(k.size() + 1 + v.size());
    combined.append(k);
    combined.push_back('=');
    combined.append(v);
    for (auto& existing : entries) {
      if (existing.size() > k.size() && existing[k.size()] == '=' &&
          std::string_view(existing).substr(0, k.size()) == k) {
        existing = std::move(combined);
        return;
      }
    }
    entries.push_back(std::move(combined));
  };

  if (environ != nullptr) {
    for (char** ep = environ; *ep != nullptr; ++ep) {
      const std::string_view entry(*ep);
      const size_t eq = entry.find('=');
      if (eq == std::string_view::npos) {
        continue;
      }
      const std::string_view key = entry.substr(0, eq);
      if (strip_sensitive && IsSensitiveEnvKey(key)) {
        continue;
      }
      entries.emplace_back(entry);
    }
  }
  for (const auto& [k, v] : overrides) {
    upsert(k, v);
  }
  return entries;
}

namespace {

bool WriteStdinNonBlockingWithBudget(int& fd,
                                     std::string_view data,
                                     int budget_ms) {
  if (fd < 0 || data.empty()) {
    CloseFd(fd);
    return true;
  }
  (void)SetNonBlocking(fd);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
  size_t off = 0;
  while (off < data.size()) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      CloseFd(fd);
      return false;
    }
    const auto rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count());
    struct pollfd pfd{fd, POLLOUT, 0};
    const int pr = ::poll(&pfd, 1, std::max(1, std::min(rem_ms, 50)));
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) {
      continue;
    }
    const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
    if (n > 0) {
      off += static_cast<size_t>(n);
    } else if (n < 0 && (errno == EINTR || errno == EAGAIN ||
                         errno == EWOULDBLOCK)) {
      continue;
    } else {
      break;
    }
  }
  CloseFd(fd);
  return off == data.size();
}

}  // namespace

std::expected<SubprocessResult, std::string> RunSubprocess(
    const SubprocessSpec& spec,
    int* exec_errno_out) {
  if (exec_errno_out) {
    *exec_errno_out = 0;
  }
  EnsureParentIgnoresSigpipe();

  // Prepare argv, envp, and cwd strings strictly BEFORE fork() so the child
  // performs zero heap allocations or libc-locking calls.
  std::vector<std::string> argv_storage;
  if (!spec.argv.empty()) {
    argv_storage = spec.argv;
  } else if (!spec.shell_command.empty()) {
    argv_storage = {"/bin/sh", "-c", spec.shell_command};
  } else {
    return std::unexpected("subprocess spec has neither argv nor shell_command");
  }
  std::vector<char*> argv_ptrs;
  argv_ptrs.reserve(argv_storage.size() + 1);
  for (auto& arg : argv_storage) {
    argv_ptrs.push_back(arg.data());
  }
  argv_ptrs.push_back(nullptr);

  std::vector<std::string> env_storage =
      BuildFilteredEnv(spec.strip_sensitive_env, spec.env_overrides);
  std::vector<char*> env_ptrs;
  env_ptrs.reserve(env_storage.size() + 1);
  for (auto& e : env_storage) {
    env_ptrs.push_back(e.data());
  }
  env_ptrs.push_back(nullptr);

  const std::string cwd_str = spec.cwd.string();

  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  int exec_pipe[2] = {-1, -1};

  auto close_all = [&]() {
    CloseFd(in_pipe[0]);
    CloseFd(in_pipe[1]);
    CloseFd(out_pipe[0]);
    CloseFd(out_pipe[1]);
    CloseFd(err_pipe[0]);
    CloseFd(err_pipe[1]);
    CloseFd(exec_pipe[0]);
    CloseFd(exec_pipe[1]);
  };

  if (::pipe2(in_pipe, O_CLOEXEC) != 0) {
    return std::unexpected("pipe2(in) failed: " + ErrnoMessage(errno));
  }

  if (spec.detached_async) {
    const pid_t pid = ::fork();
    if (pid < 0) {
      const int err = errno;
      close_all();
      return std::unexpected("fork failed: " + ErrnoMessage(err));
    }
    if (pid == 0) {
      const pid_t grand = ::fork();
      if (grand < 0) {
        ::_exit(125);
      }
      if (grand != 0) {
        ::_exit(0);
      }
      (void)::setsid();
      ::signal(SIGPIPE, SIG_DFL);
      if (!cwd_str.empty() && ::chdir(cwd_str.c_str()) != 0) {
        ::_exit(126);
      }
      if (!spec.stdin_data.empty()) {
        Dup2Inherit(in_pipe[0], STDIN_FILENO);
      } else {
        const int devnull_r = ::open("/dev/null", O_RDONLY);
        if (devnull_r >= 0) {
          Dup2Inherit(devnull_r, STDIN_FILENO);
          if (devnull_r > STDERR_FILENO) ::close(devnull_r);
        }
      }
      const int devnull_w = ::open("/dev/null", O_WRONLY);
      if (devnull_w >= 0) {
        Dup2Inherit(devnull_w, STDOUT_FILENO);
        Dup2Inherit(devnull_w, STDERR_FILENO);
        if (devnull_w > STDERR_FILENO) ::close(devnull_w);
      }
      ::execvpe(argv_ptrs[0], argv_ptrs.data(), env_ptrs.data());
      ::_exit(127);
    }
    CloseFd(in_pipe[0]);
    // Bounded non-blocking stdin feed so a detached hook/clipboard helper that
    // ignores stdin cannot deadlock while allowing large clipboard payloads.
    (void)WriteStdinNonBlockingWithBudget(in_pipe[1], spec.stdin_data, 1500);
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
      return std::unexpected("detached subprocess spawn failed");
    }
    SubprocessResult res;
    res.exit_code = 0;
    return res;
  }

  if (::pipe2(out_pipe, O_CLOEXEC) != 0 || ::pipe2(exec_pipe, O_CLOEXEC) != 0 ||
      (!spec.merge_stderr_to_stdout && ::pipe2(err_pipe, O_CLOEXEC) != 0)) {
    const int err = errno;
    close_all();
    return std::unexpected("pipe2 failed: " + ErrnoMessage(err));
  }

  const pid_t pid = ::fork();
  if (pid < 0) {
    const int err = errno;
    close_all();
    return std::unexpected("fork failed: " + ErrnoMessage(err));
  }

  if (pid == 0) {
    (void)::setpgid(0, 0);
    ::signal(SIGPIPE, SIG_DFL);
    if (!cwd_str.empty() && ::chdir(cwd_str.c_str()) != 0) {
      const int err = errno;
      (void)::write(exec_pipe[1], &err, sizeof(err));
      ::_exit(126);
    }
    if (!spec.stdin_data.empty()) {
      Dup2Inherit(in_pipe[0], STDIN_FILENO);
    } else {
      const int devnull = ::open("/dev/null", O_RDONLY);
      if (devnull >= 0) {
        Dup2Inherit(devnull, STDIN_FILENO);
        if (devnull > STDERR_FILENO) ::close(devnull);
      }
    }
    Dup2Inherit(out_pipe[1], STDOUT_FILENO);
    if (spec.merge_stderr_to_stdout) {
      Dup2Inherit(out_pipe[1], STDERR_FILENO);
    } else {
      Dup2Inherit(err_pipe[1], STDERR_FILENO);
    }
    // Original pipe FDs all carry O_CLOEXEC and close automatically on exec.
    ::execvpe(argv_ptrs[0], argv_ptrs.data(), env_ptrs.data());
    const int err = errno;
    (void)::write(exec_pipe[1], &err, sizeof(err));
    ::_exit(127);
  }

  (void)::setpgid(pid, pid);
  CloseFd(in_pipe[0]);
  CloseFd(out_pipe[1]);
  CloseFd(err_pipe[1]);
  CloseFd(exec_pipe[1]);

  if (spec.stdin_data.empty()) {
    CloseFd(in_pipe[1]);
  } else {
    (void)SetNonBlocking(in_pipe[1]);
  }
  (void)SetNonBlocking(out_pipe[0]);
  if (err_pipe[0] >= 0) {
    (void)SetNonBlocking(err_pipe[0]);
  }

  // Check if child reported chdir/exec failure via exec_pipe.
  int exec_errno = 0;
  {
    ssize_t en = 0;
    do {
      en = ::read(exec_pipe[0], &exec_errno, sizeof(exec_errno));
    } while (en < 0 && errno == EINTR);
    CloseFd(exec_pipe[0]);
    if (en == static_cast<ssize_t>(sizeof(exec_errno)) && exec_errno != 0) {
      if (exec_errno_out) {
        *exec_errno_out = exec_errno;
      }
      CloseFd(in_pipe[1]);
      CloseFd(out_pipe[0]);
      CloseFd(err_pipe[0]);
      int st = 0;
      while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
      }
      return std::unexpected("failed to execute '" + argv_storage[0] +
                             "': " + ErrnoMessage(exec_errno));
    }
  }

  SubprocessResult res;
  const bool has_timeout = spec.timeout_ms > 0;
  const auto deadline =
      has_timeout
          ? (std::chrono::steady_clock::now() +
             std::chrono::milliseconds(spec.timeout_ms))
          : std::chrono::steady_clock::time_point::max();

  size_t stdin_off = 0;
  char buf[4096];

  bool killed_for_limit = false;
  auto drain_pipe = [&](int& fd, std::string& dst, size_t max_bytes,
                        bool& truncated, bool is_stdout) {
    while (fd >= 0) {
      const ssize_t n = ::read(fd, buf, sizeof(buf));
      if (n > 0) {
        const size_t avail = static_cast<size_t>(n);
        if (is_stdout && spec.on_stdout_chunk) {
          spec.on_stdout_chunk(std::string_view(buf, avail));
        }
        if (dst.size() < max_bytes) {
          const size_t take = std::min(max_bytes - dst.size(), avail);
          dst.append(buf, take);
          if (take < avail) {
            truncated = true;
          }
        } else {
          truncated = true;
        }
        if (truncated && spec.kill_on_output_limit) {
          killed_for_limit = true;
          (void)::kill(-pid, SIGKILL);
          return;
        }
      } else if (n == 0) {
        CloseFd(fd);
      } else if (errno == EINTR) {
        continue;
      } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      } else {
        CloseFd(fd);
      }
    }
  };

  while (in_pipe[1] >= 0 || out_pipe[0] >= 0 || err_pipe[0] >= 0) {
    if (spec.is_cancelled && spec.is_cancelled()) {
      res.cancelled = true;
      (void)::kill(-pid, SIGKILL);
      break;
    }
    if (has_timeout && std::chrono::steady_clock::now() >= deadline) {
      res.timed_out = true;
      (void)::kill(-pid, SIGKILL);
      break;
    }

    struct pollfd pfds[3];
    nfds_t nfds = 0;
    int in_idx = -1, out_idx = -1, err_idx = -1;
    if (in_pipe[1] >= 0) {
      in_idx = static_cast<int>(nfds);
      pfds[nfds++] = {in_pipe[1], POLLOUT, 0};
    }
    if (out_pipe[0] >= 0) {
      out_idx = static_cast<int>(nfds);
      pfds[nfds++] = {out_pipe[0], POLLIN | POLLHUP | POLLERR, 0};
    }
    if (err_pipe[0] >= 0) {
      err_idx = static_cast<int>(nfds);
      pfds[nfds++] = {err_pipe[0], POLLIN | POLLHUP | POLLERR, 0};
    }

    int poll_ms = 50;
    if (has_timeout) {
      const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                           deadline - std::chrono::steady_clock::now())
                           .count();
      poll_ms = static_cast<int>(std::clamp<int64_t>(rem, 1, 50));
    }

    const int pr = ::poll(pfds, nfds, poll_ms);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) {
      continue;
    }

    if (in_idx >= 0 && (pfds[in_idx].revents & (POLLOUT | POLLERR | POLLHUP))) {
      while (in_pipe[1] >= 0 && stdin_off < spec.stdin_data.size()) {
        const ssize_t n = ::write(in_pipe[1], spec.stdin_data.data() + stdin_off,
                                  spec.stdin_data.size() - stdin_off);
        if (n > 0) {
          stdin_off += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
          continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          break;
        } else {
          CloseFd(in_pipe[1]);
          break;
        }
      }
      if (stdin_off >= spec.stdin_data.size()) {
        CloseFd(in_pipe[1]);
      }
    }
    if (out_idx >= 0 &&
        (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
      drain_pipe(out_pipe[0], res.stdout_data, spec.max_stdout_bytes,
                 res.stdout_truncated, /*is_stdout=*/true);
      if (killed_for_limit) break;
    }
    if (err_idx >= 0 &&
        (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
      drain_pipe(err_pipe[0], res.stderr_data, spec.max_stderr_bytes,
                 res.stderr_truncated, /*is_stdout=*/false);
      if (killed_for_limit) break;
    }
  }

  CloseFd(in_pipe[1]);
  CloseFd(out_pipe[0]);
  CloseFd(err_pipe[0]);

  // Bounded waitpid in case the child closed stdout/stderr but stayed alive.
  int status = 0;
  bool reaped = false;
  if (!res.timed_out && !res.cancelled && !killed_for_limit &&
      (has_timeout || spec.is_cancelled)) {
    while (true) {
      const pid_t w = ::waitpid(pid, &status, WNOHANG);
      if (w == pid) {
        reaped = true;
        break;
      }
      if (w < 0) {
        if (errno == EINTR) continue;
        reaped = true;
        break;
      }
      if (spec.is_cancelled && spec.is_cancelled()) {
        res.cancelled = true;
        (void)::kill(-pid, SIGKILL);
        break;
      }
      if (has_timeout && std::chrono::steady_clock::now() >= deadline) {
        res.timed_out = true;
        (void)::kill(-pid, SIGKILL);
        break;
      }
      ::poll(nullptr, 0, 15);
    }
  }
  if (!reaped) {
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
  }

  if (WIFEXITED(status)) {
    res.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    res.term_signal = WTERMSIG(status);
    res.exit_code = 128 + res.term_signal;
  } else {
    res.exit_code = -1;
  }
  return res;
}

}  // namespace orgness::util
