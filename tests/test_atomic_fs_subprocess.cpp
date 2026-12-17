#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include "test_temp_dir.hpp"
#include "util/atomic_fs.hpp"
#include "util/checkpoints.hpp"
#include "util/hooks.hpp"
#include "util/subprocess.hpp"

using namespace orgness::util;
namespace fs = std::filesystem;

namespace {

struct ScopedTempDir {
  fs::path path;
  ScopedTempDir() {
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    path = fs::temp_directory_path() /
           ("orgness_util_test_" + std::to_string(::getpid()) + "_" +
            std::to_string(ts));
    fs::create_directories(path);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

}  // namespace

TEST_CASE("WriteFileAtomic preserves executable mode and checks conflicts",
          "[util][atomic_fs]") {
  ScopedTempDir tmp;
  const fs::path script = tmp.path / "run.sh";
  REQUIRE(WriteFileAtomic(script, "#!/bin/sh\necho v1\n").has_value());
  REQUIRE(::chmod(script.c_str(), 0755) == 0);

  REQUIRE(WriteFileAtomic(script, "#!/bin/sh\necho v2\n", true).has_value());
  struct stat st{};
  REQUIRE(::stat(script.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0755);

  const auto conflict =
      WriteFileAtomicChecked(script, "v3", "stale content", /*force=*/false);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().kind == FsErrorKind::ExternalConflict);

  REQUIRE(WriteFileAtomicChecked(script, "v3", "#!/bin/sh\necho v2\n", false)
              .has_value());
  const auto content = ReadFileAll(script);
  REQUIRE(content.has_value());
  CHECK(*content == "v3");
}

TEST_CASE("ResolveWithinWorkspace blocks symlink escapes and accepts ..config",
          "[util][atomic_fs]") {
  ScopedTempDir tmp;
  const fs::path ws = tmp.path / "ws";
  const fs::path outside = tmp.path / "outside";
  fs::create_directories(ws);
  fs::create_directories(outside);
  REQUIRE(WriteFileAtomic(outside / "secret.txt", "secret").has_value());
  fs::create_directory_symlink(outside, ws / "link_out");

  // Legitimate filename starting with ".." inside workspace must succeed.
  const auto dotdot_file = ResolveWithinWorkspace(ws, "..config");
  REQUIRE(dotdot_file.has_value());
  CHECK(dotdot_file->filename() == "..config");

  // Symlink escape and parent traversal must fail.
  const auto sym = ResolveWithinWorkspace(ws, "link_out/secret.txt");
  REQUIRE_FALSE(sym.has_value());
  CHECK(sym.error().kind == FsErrorKind::EscapesWorkspace);

  const auto parent = ResolveWithinWorkspace(ws, "../outside/secret.txt");
  REQUIRE_FALSE(parent.has_value());
  CHECK(parent.error().kind == FsErrorKind::EscapesWorkspace);

  // Workspace root itself rejected unless allow_workspace_root=true.
  CHECK_FALSE(ResolveWithinWorkspace(ws, ".", false).has_value());
  CHECK(ResolveWithinWorkspace(ws, ".", true).has_value());

  // Dangling symlink pointing outside workspace must also be rejected.
  fs::create_symlink(outside / "does_not_exist.txt", ws / "dangling_out");
  const auto dangling = ResolveWithinWorkspace(ws, "dangling_out");
  REQUIRE_FALSE(dangling.has_value());
  CHECK(dangling.error().kind == FsErrorKind::EscapesWorkspace);

  // ReadFileAll must reject directories (non-regular files).
  const auto dir_read = ReadFileAll(ws);
  REQUIRE_FALSE(dir_read.has_value());
}

TEST_CASE("RevertFileCheckpoint rejects tampered meta.id and corrupted blobs",
          "[util][checkpoints]") {
  ScopedTempDir tmp;
  const fs::path ws = tmp.path / "ws";
  const fs::path session = tmp.path / "session.org";
  fs::create_directories(ws);
  REQUIRE(WriteFileAtomic(ws / "a.txt", "after").has_value());

  const auto cp_id =
      SaveFileCheckpoint(session, "a.txt", true, "before", "after");
  REQUIRE(cp_id.has_value());

  // Corrupt before.blob -> must fail sha256_before verification.
  const fs::path cp_dir = CheckpointsDirForSession(session) / *cp_id;
  REQUIRE(WriteFileAtomic(cp_dir / "before.blob", "TAMPERED").has_value());
  const auto res_corrupt = RevertFileCheckpoint(session, ws, *cp_id, false);
  CHECK(res_corrupt.status == RevertResult::Status::Error);
  CHECK(res_corrupt.message.find("sha256_before") != std::string::npos);

  // Restore valid blob, then tamper meta.json "id" to attempt path traversal.
  REQUIRE(WriteFileAtomic(cp_dir / "before.blob", "before").has_value());
  REQUIRE(WriteFileAtomic(
              cp_dir / "meta.json",
              R"({"id":"../../evil","rel_path":"a.txt","existed_before":true})")
              .has_value());
  CHECK_FALSE(LoadFileCheckpointMeta(session, *cp_id).has_value());
}

TEST_CASE("RunSubprocess handles >128 KiB bidirectional pipes without deadlock, resets SIGPIPE, and strips secrets",
          "[util][subprocess]") {
  // 1. >128 KiB stdin echoed back to stdout simultaneously (exceeds 64 KiB Linux pipe buffer).
  std::string big_payload(160 * 1024, 'A');
  big_payload.back() = '\n';
  {
    SubprocessSpec spec;
    spec.argv = {"/bin/cat"};
    spec.stdin_data = big_payload;
    spec.timeout_ms = 5000;
    const auto res = RunSubprocess(spec);
    REQUIRE(res.has_value());
    CHECK_FALSE(res->timed_out);
    CHECK(res->exit_code == 0);
    CHECK(res->stdout_data == big_payload);
  }

  // 2. SIGPIPE must be reset to SIG_DFL so pipelines like `yes | head -n 1` exit fast.
  {
    SubprocessSpec spec;
    spec.shell_command = "yes | head -n 1";
    spec.timeout_ms = 3000;
    const auto res = RunSubprocess(spec);
    REQUIRE(res.has_value());
    CHECK_FALSE(res->timed_out);
    CHECK(res->stdout_data == "y\n");
  }

  // 3. Sensitive environment variables stripped when strip_sensitive_env=true.
  {
    ::setenv("ORGNESS_TEST_API_KEY", "super-secret-value", 1);
    SubprocessSpec spec;
    spec.shell_command = "printf '%s|%s' \"$ORGNESS_TEST_API_KEY\" \"$ORGNESS_SAFE_VAR\"";
    spec.strip_sensitive_env = true;
    spec.env_overrides = {{"ORGNESS_SAFE_VAR", "ok"}};
    spec.timeout_ms = 3000;
    const auto res = RunSubprocess(spec);
    ::unsetenv("ORGNESS_TEST_API_KEY");
    REQUIRE(res.has_value());
    CHECK(res->stdout_data == "|ok");
  }

  // 4. Child closing stdout/stderr while still running still honors cancellation
  // even when timeout_ms == 0.
  {
    std::atomic<bool> cancel{false};
    std::thread stopper([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      cancel.store(true, std::memory_order_release);
    });
    SubprocessSpec spec;
    spec.shell_command = "exec >/dev/null 2>&1; sleep 10";
    spec.timeout_ms = 0;
    spec.is_cancelled = [&] { return cancel.load(std::memory_order_acquire); };
    const auto t0 = std::chrono::steady_clock::now();
    const auto res = RunSubprocess(spec);
    stopper.join();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    REQUIRE(res.has_value());
    CHECK(res->cancelled);
    CHECK(ms < 2000);
  }
}

TEST_CASE("ParseHookSpec prioritizes TIMEOUT_SEC over legacy TIMEOUT",
          "[util][hooks]") {
  const auto spec = ParseHookSpec(
      "h1",
      {{"EVENT", "post_tool"},
       {"COMMAND", "true"},
       {"TIMEOUT_SEC", "15"},
       {"TIMEOUT", "5"}});
  REQUIRE(spec.has_value());
  CHECK(spec->timeout_sec == 15);

  const auto legacy = ParseHookSpec(
      "h2",
      {{"EVENT", "post_tool"}, {"COMMAND", "true"}, {"TIMEOUT", "7"}});
  REQUIRE(legacy.has_value());
  CHECK(legacy->timeout_sec == 7);
}

TEST_CASE("Review Wave 2 FS: chained dangling symlinks, loops, ReadFileAll dirs, and long NAME_MAX writes",
          "[util][fs][security][regression]") {
  ScopedTempDir tmp;
  const fs::path ws = tmp.path / "ws";
  const fs::path outside = tmp.path / "outside";
  fs::create_directories(ws);
  fs::create_directories(outside);

  // Chained dangling symlink: link1 -> link2 -> /.../outside/nonexistent.txt
  std::error_code ec;
  fs::create_symlink(outside / "nonexistent.txt", ws / "link2", ec);
  REQUIRE_FALSE(ec);
  fs::create_symlink("link2", ws / "link1", ec);
  REQUIRE_FALSE(ec);
  const auto chain_res = ResolveWithinWorkspace(ws, "link1");
  CHECK_FALSE(chain_res.has_value());
  if (!chain_res) {
    CHECK(chain_res.error().kind == FsErrorKind::EscapesWorkspace);
  }

  // Symlink loop: loop_a -> loop_b -> loop_a
  fs::create_symlink("loop_b", ws / "loop_a", ec);
  fs::create_symlink("loop_a", ws / "loop_b", ec);
  const auto loop_res = ResolveWithinWorkspace(ws, "loop_a");
  CHECK_FALSE(loop_res.has_value());

  // ReadFileAll rejects directories cleanly.
  const auto dir_read = ReadFileAll(ws);
  CHECK_FALSE(dir_read.has_value());

  // WriteFileAtomic handles filenames close to NAME_MAX (220 bytes) cleanly.
  const std::string long_name(215, 'x');
  const fs::path long_file = ws / (long_name + ".org");
  const auto wres = WriteFileAtomic(long_file, "hello long file\n");
  REQUIRE(wres.has_value());
  const auto rres = ReadFileAll(long_file);
  REQUIRE(rres.has_value());
  CHECK(*rres == "hello long file\n");
}
