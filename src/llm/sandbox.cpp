#include "llm/sandbox.hpp"

#include "org/document.hpp"
#include "util/text.hpp"

#include <cstdlib>
#include <unistd.h>
#include <unordered_set>

namespace orgness::llm {

namespace {

namespace fs = std::filesystem;

bool PathIsAncestorOrEqual(const fs::path& ancestor, const fs::path& child) {
  std::error_code ec1, ec2;
  const fs::path a = fs::weakly_canonical(ancestor, ec1);
  const fs::path c = fs::weakly_canonical(child, ec2);
  const std::string as = (ec1 ? ancestor.lexically_normal() : a).generic_string();
  const std::string cs = (ec2 ? child.lexically_normal() : c).generic_string();
  if (as == cs) {
    return true;
  }
  if (as == "/") {
    return !cs.empty() && cs.front() == '/';
  }
  return cs.size() > as.size() && cs.starts_with(as) && cs[as.size()] == '/';
}

bool IsSensitiveEnvFilename(std::string_view fname) {
  const std::string low = util::ToLowerAscii(fname);
  return low == ".env" ||
         (low.starts_with(".env.") && low != ".env.example" &&
          low != ".env.sample" && low != ".env.template");
}

}  // namespace

SandboxMode ParseSandboxMode(std::string_view value) {
  if (util::EqualsIgnoreCaseAscii(value, "workspace")) {
    return SandboxMode::Workspace;
  }
  if (util::EqualsIgnoreCaseAscii(value, "workspace-offline")) {
    return SandboxMode::WorkspaceOffline;
  }
  return SandboxMode::None;
}

bool IsBubblewrapAvailable(fs::path* out_path) {
  static constexpr const char* kCandidates[] = {
      "/usr/bin/bwrap",
      "/bin/bwrap",
      "/usr/local/bin/bwrap",
  };
  for (const char* p : kCandidates) {
    if (::access(p, X_OK) == 0) {
      if (out_path) {
        *out_path = p;
      }
      return true;
    }
  }
  return false;
}

std::vector<std::string> BuildBwrapArgv(SandboxMode mode,
                                        const fs::path& workspace_dir,
                                        const std::string& command,
                                        const fs::path& bwrap_path) {
  if (mode == SandboxMode::None) {
    return {"/bin/sh", "-c", command};
  }
  std::error_code ec;
  const fs::path ws_canon = fs::weakly_canonical(workspace_dir, ec);
  const fs::path ws = ec ? workspace_dir.lexically_normal() : ws_canon;
  const std::string ws_str = ws.string();

  std::vector<std::string> argv = {
      bwrap_path.string(),
      "--die-with-parent",
      "--new-session",
      "--unshare-pid",
      "--unshare-ipc",
      "--unshare-uts",
      "--unshare-cgroup-try",
      "--ro-bind",
      "/",
      "/",
      "--dev",
      "/dev",
      "--proc",
      "/proc",
      "--tmpfs",
      "/tmp",
  };
  if (!PathIsAncestorOrEqual(fs::path("/run"), ws)) {
    argv.emplace_back("--tmpfs");
    argv.emplace_back("/run");
  }
  argv.emplace_back("--bind");
  argv.emplace_back(ws_str);
  argv.emplace_back(ws_str);

  // Mask sensitive credential directories unless workspace itself lives inside them.
  std::vector<fs::path> secret_dirs;
  if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
    std::error_code hec;
    const fs::path h_raw(home);
    const fs::path h_canon = fs::weakly_canonical(h_raw, hec);
    const fs::path h = hec ? h_raw.lexically_normal() : h_canon;
    secret_dirs.push_back(h / ".ssh");
    secret_dirs.push_back(h / ".gnupg");
    secret_dirs.push_back(h / ".password-store");
    secret_dirs.push_back(h / ".aws");
    secret_dirs.push_back(h / ".kube");
    secret_dirs.push_back(h / ".config" / "orgness");
  }
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && xdg[0] != '\0') {
    secret_dirs.push_back(fs::path(xdg) / "orgness");
  }
  if (const char* pdir = std::getenv("PASSWORD_STORE_DIR");
      pdir && pdir[0] != '\0') {
    secret_dirs.push_back(fs::path(pdir));
  }
  if (const char* gdir = std::getenv("GNUPGHOME"); gdir && gdir[0] != '\0') {
    secret_dirs.push_back(fs::path(gdir));
  }
  std::unordered_set<std::string> masked_dirs;
  for (const auto& sdir : secret_dirs) {
    std::error_code sec;
    const fs::path canon = fs::weakly_canonical(sdir, sec);
    const fs::path target = sec ? sdir.lexically_normal() : canon;
    std::error_code dec;
    if (fs::is_directory(target, dec) && !dec &&
        !PathIsAncestorOrEqual(target, ws) &&
        masked_dirs.insert(target.string()).second) {
      argv.emplace_back("--tmpfs");
      argv.emplace_back(target.string());
    }
  }

  // Mask top-level workspace .env* secret files with /dev/null inside sandbox.
  {
    std::error_code it_ec;
    for (fs::directory_iterator it(ws, it_ec), end; !it_ec && it != end;
         it.increment(it_ec)) {
      std::error_code fec;
      const fs::path entry_path = it->path();
      if (!IsSensitiveEnvFilename(entry_path.filename().string())) {
        continue;
      }
      if (fs::is_regular_file(entry_path, fec) && !fec) {
        argv.emplace_back("--ro-bind");
        argv.emplace_back("/dev/null");
        argv.emplace_back(entry_path.string());
      }
    }
  }

  if (mode == SandboxMode::WorkspaceOffline) {
    argv.emplace_back("--unshare-net");
  }
  argv.emplace_back("--chdir");
  argv.emplace_back(ws_str);
  argv.emplace_back("--");
  argv.emplace_back("/bin/sh");
  argv.emplace_back("-c");
  argv.emplace_back(command);
  return argv;
}

}  // namespace orgness::llm
