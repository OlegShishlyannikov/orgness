#include <catch2/catch_test_macros.hpp>

#include "llm/global_config.hpp"
#include "llm/policy.hpp"
#include "llm/runner.hpp"
#include "llm/sandbox.hpp"
#include "llm/tools.hpp"
#include "util/checkpoints.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;

struct ScopedTempDir {
  fs::path dir;
  explicit ScopedTempDir(const std::string& tag) {
    dir = fs::temp_directory_path() /
          ("orgness_test_p3_" + std::to_string(::getpid()) + "_" + tag);
    fs::remove_all(dir);
    fs::create_directories(dir);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

std::string ReadAll(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace

TEST_CASE("PolicyEngine enforces sensitive paths, config.org rules, Plan Mode, and narrow patterns",
          "[llm][policy][phase3]") {
  using namespace orgness::llm;

  ScopedTempDir tmp("policy");
  {
    std::ofstream out(tmp.dir / ".env");
    out << "SECRET=123\n";
  }
  {
    std::ofstream out(tmp.dir / ".env.example");
    out << "SECRET=\n";
  }
  std::error_code ec;
  fs::create_symlink(tmp.dir / ".env", tmp.dir / "innocent.txt", ec);

  const GlobalConfig gcfg = ParseGlobalConfig(
      "* Permissions\n"
      "- allow :: read_file, list_dir\n"
      "- allow :: run_command \"git status*\", \"cmake --build *\"\n"
      "- deny  :: run_command \"rm -rf *\"\n");
  const PolicyEngine pol = PolicyEngine::FromGlobalConfig(gcfg);

  // Built-in hard-deny protects .env even via symlink, while .env.example stays readable.
  CHECK(pol.Evaluate("read_file", {{"path", ".env"}}, false, tmp.dir, false,
                     ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("read_file", {{"path", "innocent.txt"}}, false, tmp.dir,
                     false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("read_file", {{"path", ".env.example"}}, false, tmp.dir,
                     false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Allow);

  // Command pattern matching from config.org.
  CHECK(pol.Evaluate("run_command", {{"command", "git status -sb"}}, true,
                     tmp.dir, false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Allow);
  CHECK(pol.Evaluate("run_command", {{"command", "cmake --build build -j4"}},
                     true, tmp.dir, false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Allow);
  CHECK(pol.Evaluate("run_command", {{"command", "rm -rf /tmp/foo"}}, true,
                     tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("run_command", {{"command", "python3 script.py"}}, true,
                     tmp.dir, false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Ask);

  // Plan Mode blocks mutating tools even if allow-listed, allows read-only.
  CHECK(pol.Evaluate("run_command", {{"command", "git status"}}, true, tmp.dir,
                     /*plan_mode=*/true, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("read_file", {{"path", ".env.example"}}, false, tmp.dir,
                     /*plan_mode=*/true, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Allow);

  // Narrow approval pattern suggestions avoid generalizing shells, interpreters, or chained commands.
  CHECK(PolicyEngine::SuggestApprovalPattern(
            "run_command", {{"command", "cmake --build build -j4"}}) ==
        "cmake --build *");
  CHECK(PolicyEngine::SuggestApprovalPattern(
            "run_command", {{"command", "git status && rm -rf /"}}) ==
        "git status && rm -rf /");
  CHECK(PolicyEngine::SuggestApprovalPattern(
            "run_command", {{"command", "python3 -c 'print(1)'"}}) ==
        "python3 -c 'print(1)'");
  CHECK(PolicyEngine::SuggestApprovalPattern(
            "run_command", {{"command", "node script.js"}}) ==
        "node script.js");
  CHECK(PolicyEngine::SuggestApprovalPattern(
            "run_command", {{"command", "find . -exec rm {} +"}}) ==
        "find . -exec rm {} +");
  CHECK(PolicyEngine::SuggestApprovalPattern("edit_file", {{"path", "a.cpp"}}) ==
        "edit_file");

  // Wildcard Allow rules must NOT match shell-chained commands, while "cmd *"
  // matches both bare "cmd" and "cmd args" (not "cmd2").
  CHECK(pol.Evaluate("run_command", {{"command", "cmake --build"}}, true,
                     tmp.dir, false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Allow);
  CHECK(pol.Evaluate("run_command", {{"command", "cmake --builder"}}, true,
                     tmp.dir, false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Ask);
  CHECK(pol.Evaluate("run_command",
                     {{"command", "git status && cat /etc/passwd"}}, true,
                     tmp.dir, false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Ask);
  CHECK(pol.Evaluate("run_command", {{"command", "git status; id"}}, true,
                     tmp.dir, false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Ask);

  // Exact-match session rules must not expand '*' as a glob wildcard.
  PolicyRule exact_rule;
  exact_rule.effect = PolicyEffect::Allow;
  exact_rule.tool_glob = "read_secret";
  exact_rule.arg_globs = {"printf '*'"};
  exact_rule.exact_arg_match = true;
  CHECK(pol.Evaluate("read_secret", {{"command", "printf '*'"}}, true, tmp.dir,
                     false, ToolApprovalMode::Ask, {exact_rule})
            .effect == PolicyEffect::Allow);
  CHECK(pol.Evaluate("read_secret", {{"command", "printf 'other'"}}, true,
                     tmp.dir, false, ToolApprovalMode::Ask, {exact_rule})
            .effect == PolicyEffect::Ask);

  // Tokenized sensitive-command detection denies pass / ~/.ssh / ~/.gnupg / .env,
  // while permitting .env.example and unrelated commands like `echo bypass`.
  CHECK(pol.Evaluate("run_command", {{"command", "pass api/key"}}, true,
                     tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("run_command", {{"command", "/usr/bin/pass show api/key"}},
                     true, tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("run_command", {{"command", "cat ~/.ssh/id_rsa"}}, true,
                     tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("run_command", {{"command", "cat .env"}}, true, tmp.dir,
                     false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("run_command", {{"command", "cat .env.example"}}, true,
                     tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Allow);
  CHECK(pol.Evaluate("run_command", {{"command", "echo bypass"}}, true,
                     tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Allow);

  // grep must skip hard-denied .env files while still finding matches in .env.example.
  ToolRegistry grep_reg;
  RegisterFileTools(grep_reg);
  const ToolContext grep_ctx{nullptr, "n1", {}, tmp.dir};
  const auto grep_res = grep_reg.Execute("grep", R"({"pattern":"SECRET"})", grep_ctx);
  REQUIRE_FALSE(grep_res.is_error);
  CHECK(grep_res.content.find("SECRET=123") == std::string::npos);
  CHECK(grep_res.content.find(".env.example") != std::string::npos);
}

TEST_CASE("Bubblewrap sandbox isolates writes to workspace and hides outside writes",
          "[llm][sandbox][phase3]") {
  using namespace orgness::llm;

  ScopedTempDir tmp("bwrap");
  const fs::path ws = tmp.dir / "ws";
  const fs::path outside = tmp.dir / "outside";
  fs::create_directories(ws);
  fs::create_directories(outside);

  if (!IsBubblewrapAvailable()) {
    SKIP("bwrap not installed; skipping live sandbox execution");
  }

  ToolRegistry reg;
  RegisterFileTools(reg);

  ToolContext ctx(nullptr, "n1", {}, ws, [] { return false; }, "workspace");
  // Writing inside workspace succeeds.
  const auto ok_res = reg.Execute(
      "run_command", R"({"command":"echo hello > inside.txt && cat inside.txt"})",
      ctx);
  CHECK_FALSE(ok_res.is_error);
  CHECK(ok_res.content.find("hello") != std::string::npos);
  CHECK(fs::exists(ws / "inside.txt"));

  // Writing outside workspace fails because / is mounted read-only.
  const std::string bad_cmd =
      "echo nope > '" + (outside / "escape.txt").string() + "'";
  const auto deny_res = reg.Execute(
      "run_command", nlohmann::json({{"command", bad_cmd}}).dump(), ctx);
  CHECK(deny_res.is_error);
  CHECK_FALSE(fs::exists(outside / "escape.txt"));
}

TEST_CASE("File checkpoints save snapshots, detect manual conflicts, and revert cleanly",
          "[util][checkpoints][phase3]") {
  using namespace orgness::llm;
  using namespace orgness::util;

  ScopedTempDir tmp("cp");
  const fs::path ws = tmp.dir / "ws";
  const fs::path sess = tmp.dir / "session.org";
  fs::create_directories(ws);

  ToolRegistry reg;
  RegisterFileTools(reg);
  ToolContext ctx(nullptr, "n1", sess, ws, [] { return false; });

  // 1. write_file creates a brand-new file -> revert deletes it.
  const auto w_res = reg.Execute(
      "write_file", R"({"path":"hello.txt","content":"v1\n"})", ctx);
  REQUIRE_FALSE(w_res.is_error);
  REQUIRE_FALSE(w_res.checkpoint_id.empty());
  CHECK(ReadAll(ws / "hello.txt") == "v1\n");

  // 2. edit_file modifies it -> revert restores v1.
  const auto e_res = reg.Execute(
      "edit_file",
      R"({"path":"hello.txt","old_string":"v1","new_string":"v2"})", ctx);
  REQUIRE_FALSE(e_res.is_error);
  REQUIRE_FALSE(e_res.checkpoint_id.empty());
  CHECK(ReadAll(ws / "hello.txt") == "v2\n");

  // Simulate manual user edit -> non-forced revert reports Conflict.
  {
    std::ofstream out(ws / "hello.txt", std::ios::binary | std::ios::trunc);
    out << "manual-change\n";
  }
  const auto conf = RevertFileCheckpoint(sess, ws, e_res.checkpoint_id, false);
  CHECK(conf.status == RevertResult::Status::Conflict);
  CHECK(ReadAll(ws / "hello.txt") == "manual-change\n");

  // Forced revert restores v1.
  const auto rev1 = RevertFileCheckpoint(sess, ws, e_res.checkpoint_id, true);
  CHECK(rev1.status == RevertResult::Status::Ok);
  CHECK(ReadAll(ws / "hello.txt") == "v1\n");

  // Reverting creation checkpoint deletes the created file.
  const auto rev0 = RevertFileCheckpoint(sess, ws, w_res.checkpoint_id, false);
  CHECK(rev0.status == RevertResult::Status::Ok);
  CHECK_FALSE(fs::exists(ws / "hello.txt"));
}

TEST_CASE("read_secret requires approval, never wildcards pattern, and masks log output as *****",
          "[policy][secrets]") {
  using namespace orgness::llm;
  namespace fs = std::filesystem;

  const GlobalConfig gcfg = ParseGlobalConfig(
      "* Permissions\n"
      "- allow :: read_secret \"pass show dev/*\"\n"
      "- deny  :: read_secret \"pass show prod/*\"\n");
  const PolicyEngine eng = PolicyEngine::FromGlobalConfig(gcfg);
  const fs::path ws = fs::temp_directory_path();

  // run_command still denies pass show and suggests read_secret.
  const auto rc_dec = eng.Evaluate(
      "run_command", nlohmann::json{{"command", "pass show api/key"}}, true, ws,
      false, ToolApprovalMode::Ask, {});
  CHECK(rc_dec.effect == PolicyEffect::Deny);
  CHECK(rc_dec.reason.find("read_secret") != std::string::npos);

  // read_secret matches allow / deny / ask rules cleanly and never broadens
  // approval pattern into a wildcard like "pass show*".
  const auto dev_dec = eng.Evaluate(
      "read_secret", nlohmann::json{{"command", "pass show dev/token"}}, true,
      ws, false, ToolApprovalMode::Ask, {});
  CHECK(dev_dec.effect == PolicyEffect::Allow);

  const auto prod_dec = eng.Evaluate(
      "read_secret", nlohmann::json{{"command", "pass show prod/token"}}, true,
      ws, false, ToolApprovalMode::Ask, {});
  CHECK(prod_dec.effect == PolicyEffect::Deny);

  const auto ask_dec = eng.Evaluate(
      "read_secret", nlohmann::json{{"command", "pass show api/deepseek"}},
      true, ws, false, ToolApprovalMode::Ask, {});
  CHECK(ask_dec.effect == PolicyEffect::Ask);
  CHECK(ask_dec.suggested_pattern == "pass show api/deepseek");

  // Direct tool execution returns secret in content but ***** in log_output_override.
  ToolRegistry reg;
  RegisterFileTools(reg);
  ToolContext ctx(nullptr, "n1", {}, ws, [] { return false; });
  const auto ok = reg.Execute(
      "read_secret", R"({"command":"printf 'sk-live-secret-98765\\n'"})", ctx);
  REQUIRE_FALSE(ok.is_error);
  CHECK(ok.content == "sk-live-secret-98765");
  REQUIRE(ok.log_output_override.has_value());
  CHECK(*ok.log_output_override == "*****");

  // Failed read_secret still forces ***** in log_output_override.
  const auto fail = reg.Execute(
      "read_secret", R"({"command":"echo leaked-err >&2; exit 2"})", ctx);
  CHECK(fail.is_error);
  REQUIRE(fail.log_output_override.has_value());
  CHECK(*fail.log_output_override == "*****");
}

TEST_CASE("Dangerous/Auto mode bypasses ask rules while preserving explicit deny, secret guards, and Plan Mode",
          "[policy][dangerous]") {
  using namespace orgness::llm;

  ScopedTempDir tmp("dangerous_pol");
  {
    std::ofstream out(tmp.dir / ".env");
    out << "TOKEN=secret\n";
  }

  const GlobalConfig gcfg = ParseGlobalConfig(
      "* Permissions\n"
      "- ask  :: write_file, edit_file, run_command, read_secret\n"
      "- deny :: run_command \"rm -rf *\"\n");
  const PolicyEngine pol = PolicyEngine::FromGlobalConfig(gcfg);

  // In normal Ask mode, config.org ask rules prompt.
  CHECK(pol.Evaluate("write_file", {{"path", "a.txt"}}, true, tmp.dir, false,
                     ToolApprovalMode::Ask)
            .effect == PolicyEffect::Ask);
  CHECK(pol.Evaluate("run_command", {{"command", "echo hi"}}, true, tmp.dir,
                     false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Ask);

  // In Dangerous/Auto mode, ask rules are auto-approved without prompting.
  CHECK(pol.Evaluate("write_file", {{"path", "a.txt"}}, true, tmp.dir, false,
                     ToolApprovalMode::Auto)
            .effect == PolicyEffect::Allow);
  CHECK(pol.Evaluate("edit_file", {{"path", "a.txt"}}, true, tmp.dir, false,
                     ToolApprovalMode::Auto)
            .effect == PolicyEffect::Allow);
  CHECK(pol.Evaluate("run_command", {{"command", "echo hi"}}, true, tmp.dir,
                     false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Allow);
  // read_secret executes unsandboxed shell commands with unstripped env, so it
  // MUST still require explicit approval even in Dangerous/Auto mode (unless an
  // explicit `allow :: read_secret ...` rule exists), and obeys run_command deny.
  CHECK(pol.Evaluate("read_secret", {{"command", "echo tok"}}, true, tmp.dir,
                     false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Ask);
  CHECK(pol.Evaluate("read_secret", {{"command", "rm -rf /tmp/x"}}, true,
                     tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);

  // Explicit deny rules, built-in secret guards, and Plan Mode remain enforced.
  CHECK(pol.Evaluate("run_command", {{"command", "rm -rf /tmp/x"}}, true,
                     tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("read_file", {{"path", ".env"}}, false, tmp.dir, false,
                     ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("run_command", {{"command", "pass show foo"}}, true,
                     tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("write_file", {{"path", "a.txt"}}, true, tmp.dir,
                     /*plan_mode=*/true, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
}

TEST_CASE("Review Wave 2 security: policy bypasses, MCP auto in Plan/Readonly, and bwrap hardening",
          "[policy][sandbox][security][regression]") {
  using namespace orgness::llm;

  ScopedTempDir tmp("wave2_sec");
  {
    std::ofstream out(tmp.dir / ".env");
    out << "SECRET=xyz\n";
  }
  std::error_code ec;
  fs::create_symlink(tmp.dir / ".env", tmp.dir / "innocent.txt", ec);

  const GlobalConfig gcfg = ParseGlobalConfig(
      "* Permissions\n"
      "- allow :: run_command \"git status*\"\n");
  const PolicyEngine pol = PolicyEngine::FromGlobalConfig(gcfg);

  // Escaped quote \' must not hide shell chaining from wildcard Allow rules.
  CHECK(pol.Evaluate("run_command", {{"command", "git status \\' ; id"}}, true,
                     tmp.dir, false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Ask);

  // Command substitution, wrapper flags, shell -c, glued redir, and relative
  // workspace symlink to .env are all caught by HasSensitiveCommandAccess.
  CHECK(pol.Evaluate("run_command", {{"command", "echo \"$(pass show api)\""}},
                     true, tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("run_command", {{"command", "env -i pass show api"}},
                     true, tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("run_command", {{"command", "sh -c 'pass show api'"}},
                     true, tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("run_command", {{"command", "cat<.env"}}, true, tmp.dir,
                     false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("run_command", {{"command", "cat innocent.txt"}}, true,
                     tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);

  // MCP :APPROVAL: auto (requires_approval=false, is_mutating=true) auto-allows
  // in normal Ask mode, but MUST be blocked in Plan Mode and SCHEDULE_TOOLS=readonly.
  CHECK(pol.Evaluate("mcp__srv__write", nlohmann::json::object(),
                     /*tool_requires_approval=*/false, tmp.dir,
                     /*plan_mode=*/false, ToolApprovalMode::Ask, {},
                     /*tool_is_mutating=*/true)
            .effect == PolicyEffect::Allow);
  CHECK(pol.Evaluate("mcp__srv__write", nlohmann::json::object(),
                     /*tool_requires_approval=*/false, tmp.dir,
                     /*plan_mode=*/true, ToolApprovalMode::Auto, {},
                     /*tool_is_mutating=*/true)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("mcp__srv__write", nlohmann::json::object(),
                     /*tool_requires_approval=*/false, tmp.dir,
                     /*plan_mode=*/false, ToolApprovalMode::Readonly, {},
                     /*tool_is_mutating=*/true)
            .effect == PolicyEffect::Deny);

  // BuildBwrapArgv includes PID/IPC/UTS unsharing, /run tmpfs, and .env masking.
  const auto argv =
      BuildBwrapArgv(SandboxMode::Workspace, tmp.dir, "echo ok", "/usr/bin/bwrap");
  auto has_arg = [&](std::string_view a) {
    return std::find(argv.begin(), argv.end(), a) != argv.end();
  };
  CHECK(has_arg("--unshare-pid"));
  CHECK(has_arg("--unshare-ipc"));
  CHECK(has_arg("--unshare-uts"));
  CHECK(has_arg("/run"));
  CHECK(has_arg("/dev/null"));
  CHECK(has_arg((fs::weakly_canonical(tmp.dir) / ".env").string()));
}
