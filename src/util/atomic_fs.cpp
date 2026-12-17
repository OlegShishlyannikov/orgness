#include "util/atomic_fs.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace orgness::util {

namespace {

namespace fs = std::filesystem;

std::atomic<uint64_t> g_tmp_seq{1};

void FsyncParentDirBestEffort(const fs::path& dir) {
  if (dir.empty()) {
    return;
  }
  const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd >= 0) {
    (void)::fsync(dfd);
    ::close(dfd);
  }
}

std::string ErrnoMessage(int err) {
  return std::error_code(err, std::generic_category()).message();
}

// Component-by-component symlink resolver that follows arbitrarily chained
// symlinks (including dangling chains like link1 -> link2 -> /tmp/newfile)
// up to POSIX SYMLOOP_MAX (40), failing closed on symlink loops or unexpected
// lstat/readlink errors.
std::expected<fs::path, FsError> ResolvePathFollowingSymlinks(
    const fs::path& abs_input) {
  constexpr int kMaxSymlinkHops = 40;
  std::deque<fs::path> pending;
  for (const auto& part : abs_input) {
    if (part.empty() || part == abs_input.root_path()) {
      continue;
    }
    pending.push_back(part);
  }
  fs::path resolved = abs_input.root_path().empty() ? fs::path("/")
                                                    : abs_input.root_path();
  int hops = 0;
  while (!pending.empty()) {
    fs::path comp = std::move(pending.front());
    pending.pop_front();
    if (comp.empty() || comp == ".") {
      continue;
    }
    if (comp == "..") {
      if (resolved != resolved.root_path()) {
        resolved = resolved.parent_path();
        if (resolved.empty()) {
          resolved = "/";
        }
      }
      continue;
    }
    fs::path next = resolved / comp;
    struct stat st{};
    if (::lstat(next.c_str(), &st) == 0) {
      if (S_ISLNK(st.st_mode)) {
        if (++hops > kMaxSymlinkHops) {
          return std::unexpected(FsError{FsErrorKind::InvalidPath,
                                         "too many levels of symbolic links"});
        }
        std::error_code tgt_ec;
        fs::path target = fs::read_symlink(next, tgt_ec);
        if (tgt_ec) {
          return std::unexpected(FsError{FsErrorKind::InvalidPath,
                                         "cannot read symlink: " +
                                             tgt_ec.message()});
        }
        std::vector<fs::path> target_parts;
        for (const auto& tp : target) {
          if (tp.empty() || tp == target.root_path()) {
            continue;
          }
          target_parts.push_back(tp);
        }
        if (target.is_absolute()) {
          resolved = target.root_path().empty() ? fs::path("/")
                                                : target.root_path();
        }
        for (auto it = target_parts.rbegin(); it != target_parts.rend(); ++it) {
          pending.push_front(std::move(*it));
        }
        continue;
      }
      resolved = std::move(next);
    } else {
      const int err = errno;
      if (err == ENOENT || err == ENOTDIR) {
        resolved = std::move(next);
      } else {
        return std::unexpected(
            FsError{FsErrorKind::InvalidPath,
                    "cannot inspect path '" + next.string() +
                        "': " + ErrnoMessage(err)});
      }
    }
  }
  while (resolved.filename().empty() && resolved != resolved.root_path()) {
    resolved = resolved.parent_path();
  }
  return resolved;
}

}  // namespace

fs::path ExpandTilde(std::string_view raw) {
  if (raw == "~" || raw.starts_with("~/")) {
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
      return fs::path(std::string(home) + std::string(raw.substr(1)));
    }
  }
  return fs::path(raw);
}

std::expected<fs::path, FsError> ResolveWithinWorkspace(
    const fs::path& workspace_dir,
    std::string_view candidate_path,
    bool allow_workspace_root) {
  if (workspace_dir.empty() || candidate_path.empty()) {
    return std::unexpected(
        FsError{FsErrorKind::InvalidPath, "workspace or path is empty"});
  }
  if (candidate_path.find('\0') != std::string_view::npos) {
    return std::unexpected(
        FsError{FsErrorKind::InvalidPath, "invalid NUL byte in path"});
  }
  std::error_code cwd_ec;
  fs::path ws_abs = workspace_dir;
  if (ws_abs.is_relative()) {
    const fs::path cur = fs::current_path(cwd_ec);
    if (cwd_ec) {
      return std::unexpected(FsError{FsErrorKind::InvalidPath,
                                     "cannot determine cwd: " +
                                         cwd_ec.message()});
    }
    ws_abs = cur / ws_abs;
  }
  auto ws_res = ResolvePathFollowingSymlinks(ws_abs);
  if (!ws_res || ws_res->empty()) {
    return std::unexpected(
        ws_res ? FsError{FsErrorKind::InvalidPath, "invalid workspace directory"}
               : std::move(ws_res.error()));
  }
  fs::path ws_canon = std::move(*ws_res);

  fs::path raw = ExpandTilde(candidate_path);
  if (raw.is_relative()) {
    raw = ws_canon / raw;
  }
  auto target_res = ResolvePathFollowingSymlinks(raw);
  if (!target_res) {
    return std::unexpected(std::move(target_res.error()));
  }
  fs::path target_canon = std::move(*target_res);

  // Component-wise prefix check prevents both symlink escapes and false
  // positives on filenames starting with ".." (like "..config").
  auto ws_it = ws_canon.begin();
  auto tgt_it = target_canon.begin();
  for (; ws_it != ws_canon.end(); ++ws_it, ++tgt_it) {
    if (tgt_it == target_canon.end() || *ws_it != *tgt_it) {
      return std::unexpected(FsError{FsErrorKind::EscapesWorkspace,
                                     "path escapes workspace: " +
                                         std::string(candidate_path)});
    }
  }
  if (!allow_workspace_root && tgt_it == target_canon.end()) {
    return std::unexpected(FsError{FsErrorKind::EscapesWorkspace,
                                   "path refers to workspace root itself"});
  }
  return target_canon;
}

std::expected<std::string, FsError> ReadFileAll(const fs::path& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    const int err = errno;
    return std::unexpected(FsError{FsErrorKind::IoError,
                                   "cannot open file '" + path.string() +
                                       "': " + ErrnoMessage(err)});
  }
  struct FdGuard {
    int fd;
    ~FdGuard() {
      if (fd >= 0) ::close(fd);
    }
  } guard{fd};

  struct stat st{};
  if (::fstat(fd, &st) != 0) {
    const int err = errno;
    return std::unexpected(FsError{FsErrorKind::IoError,
                                   "cannot stat file '" + path.string() +
                                       "': " + ErrnoMessage(err)});
  }
  if (!S_ISREG(st.st_mode)) {
    return std::unexpected(
        FsError{FsErrorKind::IoError, "not a regular file: " + path.string()});
  }

  std::string out;
  if (st.st_size > 0 && st.st_size < static_cast<off_t>(64 * 1024 * 1024)) {
    out.reserve(static_cast<size_t>(st.st_size));
  }
  char buf[16384];
  while (true) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      out.append(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno == EINTR) {
      continue;
    } else {
      const int err = errno;
      return std::unexpected(FsError{FsErrorKind::IoError,
                                     "error reading file '" + path.string() +
                                         "': " + ErrnoMessage(err)});
    }
  }
  return out;
}

std::expected<void, FsError> WriteFileAtomic(const fs::path& path,
                                             std::string_view content,
                                             bool preserve_mode,
                                             bool private_mode) {
  if (path.empty()) {
    return std::unexpected(
        FsError{FsErrorKind::InvalidPath, "empty destination path"});
  }
  const fs::path parent =
      path.parent_path().empty() ? fs::path(".") : path.parent_path();
  std::error_code dir_ec;
  fs::create_directories(parent, dir_ec);
  if (dir_ec) {
    return std::unexpected(FsError{
        FsErrorKind::IoError,
        "cannot create directory '" + parent.string() + "': " + dir_ec.message()});
  }

  mode_t target_mode = private_mode ? static_cast<mode_t>(0600)
                                    : static_cast<mode_t>(0644);
  bool enforce_mode = private_mode;
  if (!private_mode && preserve_mode) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
      target_mode = st.st_mode & 0777;
      enforce_mode = true;
    }
  }

  // Open a unique temp file with O_CREAT | O_EXCL | O_NOFOLLOW to prevent
  // symlink attacks and intra-process temp-file collisions.
  int fd = -1;
  fs::path tmp_path;
  std::string base = path.filename().string();
  // Keep temp filename safely below POSIX NAME_MAX (255 bytes).
  if (base.size() > 180) {
    base.resize(180);
  }
  const auto pid = static_cast<unsigned long long>(::getpid());
  for (int attempt = 0; attempt < 64; ++attempt) {
    const uint64_t seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
    tmp_path = parent / ("." + base + ".orgness.tmp." + std::to_string(pid) +
                         "." + std::to_string(seq));
    fd = ::open(tmp_path.c_str(),
                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                target_mode);
    if (fd >= 0) {
      break;
    }
    if (errno != EEXIST) {
      return std::unexpected(FsError{FsErrorKind::IoError,
                                     "cannot open temp file '" +
                                         tmp_path.string() +
                                         "': " + ErrnoMessage(errno)});
    }
  }
  if (fd < 0) {
    return std::unexpected(
        FsError{FsErrorKind::IoError, "failed to allocate unique temp file"});
  }

  if (enforce_mode && ::fchmod(fd, target_mode) != 0) {
    const int err = errno;
    if (private_mode) {
      ::close(fd);
      ::unlink(tmp_path.c_str());
      return std::unexpected(FsError{FsErrorKind::IoError,
                                     "fchmod(0600) failed: " + ErrnoMessage(err)});
    }
  }

  size_t written = 0;
  while (written < content.size()) {
    const ssize_t n =
        ::write(fd, content.data() + written, content.size() - written);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) {
        continue;
      }
      const int err = (n < 0) ? errno : EIO;
      ::close(fd);
      ::unlink(tmp_path.c_str());
      return std::unexpected(FsError{FsErrorKind::IoError,
                                     "write failed: " + ErrnoMessage(err)});
    }
    written += static_cast<size_t>(n);
  }

  if (::fsync(fd) != 0) {
    const int err = errno;
    ::close(fd);
    ::unlink(tmp_path.c_str());
    return std::unexpected(
        FsError{FsErrorKind::IoError, "fsync failed: " + ErrnoMessage(err)});
  }
  if (::close(fd) != 0) {
    const int err = errno;
    ::unlink(tmp_path.c_str());
    return std::unexpected(
        FsError{FsErrorKind::IoError, "close failed: " + ErrnoMessage(err)});
  }

  if (::rename(tmp_path.c_str(), path.c_str()) != 0) {
    const int err = errno;
    ::unlink(tmp_path.c_str());
    return std::unexpected(FsError{FsErrorKind::IoError,
                                   "rename failed: " + ErrnoMessage(err)});
  }
  FsyncParentDirBestEffort(parent);
  return {};
}

std::expected<void, FsError> WriteFileAtomicChecked(
    const fs::path& path,
    std::string_view content,
    std::string_view expected_disk_content,
    bool force) {
  if (!force) {
    std::error_code ec;
    const auto st = fs::symlink_status(path, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
      return std::unexpected(FsError{FsErrorKind::IoError,
                                     "cannot inspect '" + path.string() +
                                         "': " + ec.message()});
    }
    if (!ec && fs::exists(st)) {
      auto disk = ReadFileAll(path);
      if (!disk) {
        return std::unexpected(std::move(disk.error()));
      }
      if (*disk != expected_disk_content) {
        return std::unexpected(
            FsError{FsErrorKind::ExternalConflict,
                    "file changed on disk since last load/save"});
      }
    }
  }
  return WriteFileAtomic(path, content, /*preserve_mode=*/true);
}

fs::path ArtifactsDirForSession(const fs::path& session_path) {
  const fs::path parent = session_path.parent_path();
  std::string stem = session_path.stem().string();
  if (stem.empty()) {
    stem = "session";
  }
  return parent.empty() ? fs::path(stem + ".artifacts")
                        : (parent / (stem + ".artifacts"));
}

}  // namespace orgness::util
