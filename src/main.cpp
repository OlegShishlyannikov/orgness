#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include "llm/global_config.hpp"
#include "llm/http_stream.hpp"
#include "org/parser.hpp"
#include "ui/viewer_app.hpp"
#include "util/log.hpp"

#if defined(ORGNESS_PROFILING_ENABLED)
#include <gperftools/profiler.h>
#include <unistd.h>
#endif

#if defined(ORGNESS_SANITIZERS_ENABLED)
extern "C" {
// Route interactive TUI sanitizer reports to dedicated log files so they are
// never swallowed or corrupted by FTXUI's alternate screen buffer.
const char* __asan_default_options() {
  return "verify_asan_link_order=0:detect_leaks=1:"
         "detect_stack_use_after_return=1:"
         "check_initialization_order=1:strict_init_order=1:"
         "symbolize=1:"
         "log_path=" ORGNESS_SANITIZER_LOG_DIR "/asan.log";
}

const char* __ubsan_default_options() {
  return "print_stacktrace=1:halt_on_error=0:"
         "log_path=" ORGNESS_SANITIZER_LOG_DIR "/ubsan.log";
}

const char* __lsan_default_options() {
  // Compiled with -fno-omit-frame-pointer, so LSan's default fast frame-pointer
  // unwinder gives accurate leak stacks without slow DWARF unwinding on every
  // malloc() during interactive TUI rendering/parsing.
  return "print_suppressions=1";
}
}
#endif

namespace {

void PrintUsage(std::ostream& out) {
  out << "usage: orgness [file.org] [--no-kitty] [--dangerous] [--debug-keys]"
#if defined(ORGNESS_PROFILING_ENABLED)
      << " [--profile <path>]"
#endif
      << " [--help]\n";
}

#if defined(ORGNESS_PROFILING_ENABLED)
struct CpuProfileGuard {
  std::string path;
  bool active = false;

  explicit CpuProfileGuard(std::string p) : path(std::move(p)) {
    if (!path.empty()) {
      active = (ProfilerStart(path.c_str()) != 0);
      if (!active) {
        orgness::util::Log().warn("failed to start cpu profiler path='{}'",
                                  path);
      }
    }
  }

  ~CpuProfileGuard() {
    if (active) {
      ProfilerFlush();
      ProfilerStop();
      orgness::util::Log().info("cpu profile written path='{}'", path);
    }
  }

  CpuProfileGuard(const CpuProfileGuard&) = delete;
  CpuProfileGuard& operator=(const CpuProfileGuard&) = delete;
};
#endif

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path file_path;
  orgness::ui::ViewerOptions options;
#if defined(ORGNESS_PROFILING_ENABLED)
  std::string profile_path;
#endif

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      PrintUsage(std::cout);
      return 0;
    }

    if (arg == "--no-kitty") {
      options.use_kitty = false;
      continue;
    }

    if (arg == "--dangerous") {
      options.dangerous_mode = true;
      continue;
    }

    if (arg == "--debug-keys") {
      options.debug_keys = true;
      continue;
    }
#if defined(ORGNESS_PROFILING_ENABLED)
    if (arg == "--profile") {
      if (i + 1 >= argc || argv[i + 1][0] == '\0' || argv[i + 1][0] == '-') {
        std::cerr << "--profile requires an output path\n";
        PrintUsage(std::cerr);
        return 1;
      }
      profile_path = argv[++i];
      continue;
    }
#endif
    if (!arg.empty() && arg[0] == '-') {
      std::cerr << "unknown option: " << arg << "\n";
      PrintUsage(std::cerr);
      return 1;
    }

    if (!file_path.empty()) {
      std::cerr << "unexpected argument: " << arg << "\n";
      PrintUsage(std::cerr);
      return 1;
    }
    file_path = arg;
  }

  if (file_path.empty()) {
    const std::filesystem::path demo = "examples/demo.org";
    if (!std::filesystem::exists(demo)) {
      PrintUsage(std::cerr);
      return 1;
    }
    file_path = demo;
  }

  orgness::util::InitLogging();
  orgness::llm::EnsureCurlGlobalInitialized();

  orgness::org::OrgDocument doc;
  std::error_code exists_ec;
  const auto fstatus = std::filesystem::symlink_status(file_path, exists_ec);
  const bool path_missing =
      (exists_ec == std::errc::no_such_file_or_directory) ||
      (!exists_ec && !std::filesystem::exists(fstatus) &&
       !std::filesystem::is_symlink(fstatus));
  if (path_missing) {
    std::error_code cwd_ec;
    const auto pwd = std::filesystem::current_path(cwd_ec);
    std::string init;
    if (!cwd_ec && !pwd.empty()) {
      init += "#+CWD: " + pwd.string() + "\n";
    }
    const auto gcfg = orgness::llm::LoadGlobalConfig();
    if (const auto prof = gcfg.GetDefault("PROFILE"); prof && !prof->empty()) {
      init += "#+PROFILE: " + std::string(*prof) + "\n";
    }
    doc = orgness::org::ParseOrg(init);
  } else {
    auto parsed = orgness::org::ParseOrgFile(file_path);
    if (!parsed.document.has_value()) {
      std::cerr << parsed.error << "\n";
      return 1;
    }
    doc = std::move(*parsed.document);
  }

  options.file_path = file_path;
  options.display_name = file_path.filename().string();

  if (options.display_name.empty()) {
    options.display_name = file_path.string();
  }

#if defined(ORGNESS_PROFILING_ENABLED)
  // If CPUPROFILE env var is already set, gperftools manages profiling
  // automatically; otherwise start profiling explicitly via RAII guard.
  const char* env_cpuprofile = std::getenv("CPUPROFILE");
  const bool env_manages = (env_cpuprofile && env_cpuprofile[0] != '\0');
  if (!env_manages && profile_path.empty()) {
    profile_path = std::string(ORGNESS_PROFILE_OUTPUT_DIR) + "/orgness." +
                   std::to_string(static_cast<long>(::getpid())) + ".prof";
  }
  CpuProfileGuard cpu_profile(env_manages ? std::string{} : profile_path);
#endif
  const char* term = std::getenv("TERM");
  const char* tmux = std::getenv("TMUX");
  orgness::util::Log().info(
      "startup file='{}' kitty={} dangerous={} term='{}' tmux={}",
      file_path.string(), options.use_kitty, options.dangerous_mode,
      term ? term : "", (tmux && tmux[0] != '\0'));

  const int rc = orgness::ui::RunViewer(doc, options);
  orgness::util::Log().info("exit rc={}", rc);
  return rc;
}
