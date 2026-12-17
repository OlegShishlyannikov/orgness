#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "test_temp_dir.hpp"
#include "util/babel.hpp"

using namespace orgness::util;

namespace {

using TempDir = orgness::test::ScopedTempDir;

}  // namespace

TEST_CASE("ParseBabelHeaderArgs parses file, dir, db, results, and clamped timeout",
          "[util][babel]") {
  const auto a = ParseBabelHeaderArgs(
      ":file \"my plot.png\" :dir '~/work dir' :db data.sqlite :results output raw :timeout 999");
  CHECK(a.file == "my plot.png");
  CHECK(a.dir == "~/work dir");
  CHECK(a.db == "data.sqlite");
  CHECK(a.mode == BabelResultsMode::Raw);
  CHECK(a.timeout_sec == 600);

  const auto b = ParseBabelHeaderArgs(":results silent :timeout 5");
  CHECK(b.mode == BabelResultsMode::Silent);
  CHECK(b.timeout_sec == 5);

  const auto c = ParseBabelHeaderArgs(":results file :timeout -2");
  CHECK(c.mode == BabelResultsMode::File);
  CHECK(c.timeout_sec == 30);
}

TEST_CASE("EscapeOrgExampleBody protects headings, directives, and escaped commas",
          "[util][babel]") {
  const std::string in =
      "plain 2 * 3\n"
      "* heading\n"
      "  ** nested\n"
      "#+end_example\n"
      ",*already\n"
      "  ,#+already\n";
  const std::string expected =
      "plain 2 * 3\n"
      ",* heading\n"
      "  ,** nested\n"
      ",#+end_example\n"
      ",,*already\n"
      "  ,,#+already";
  CHECK(EscapeOrgExampleBody(in) == expected);
}

TEST_CASE("UpsertBabelResultInBody inserts, replaces various result shapes, and removes",
          "[util][babel]") {
  const std::string base =
      "intro\n"
      "#+begin_src bash\n"
      "echo hi\n"
      "#+end_src\n"
      "\n"
      "#+begin_src bash\n"
      "echo second\n"
      "#+end_src";

  // Initial insert under first block leaves second block untouched.
  const auto r1 = UpsertBabelResultInBody(
      base, 0, "echo hi", "#+RESULTS:\n#+begin_example\nhi\n#+end_example");
  REQUIRE(r1.has_value());
  CHECK(*r1 ==
        "intro\n"
        "#+begin_src bash\n"
        "echo hi\n"
        "#+end_src\n"
        "\n"
        "#+RESULTS:\n"
        "#+begin_example\n"
        "hi\n"
        "#+end_example\n"
        "\n"
        "#+begin_src bash\n"
        "echo second\n"
        "#+end_src");

  // Replace example block with file link paragraph.
  const auto r2 =
      UpsertBabelResultInBody(*r1, 0, "echo hi", "#+RESULTS:\n[[file:out.png]]");
  REQUIRE(r2.has_value());
  CHECK(r2->find("hi\n#+end_example") == std::string::npos);
  CHECK(r2->find("#+RESULTS:\n[[file:out.png]]\n\n#+begin_src bash\necho second") !=
        std::string::npos);

  // Replace fixed-width lines and drawers cleanly.
  const std::string fw =
      "#+begin_src sh\nx\n#+end_src\n#+RESULTS:\n: a\n: b\ntail";
  const auto r3 = UpsertBabelResultInBody(fw, 0, "x", "#+RESULTS:\n: c");
  REQUIRE(r3.has_value());
  CHECK(*r3 == "#+begin_src sh\nx\n#+end_src\n\n#+RESULTS:\n: c\n\ntail");

  const std::string drw =
      "#+begin_src sh\nx\n#+end_src\n#+RESULTS:\n:RESULTS:\nold\n:END:\ntail";
  const auto r4 = UpsertBabelResultInBody(drw, 0, "x", "");
  REQUIRE(r4.has_value());
  CHECK(*r4 == "#+begin_src sh\nx\n#+end_src\n\ntail");

  // Missing / modified code fails safely with std::nullopt.
  CHECK_FALSE(UpsertBabelResultInBody(base, 0, "echo changed", "#+RESULTS:\n: x")
                  .has_value());
}

TEST_CASE("RunBabelBlock executes bash, auto-saves stdout PNG, handles :file, C, and cancel",
          "[util][babel]") {
  TempDir tmp("orgness_test_babel");
  const std::filesystem::path session = tmp.path / "session.org";
  std::atomic<bool> cancel{false};

  // Text stdout via bash.
  BabelRequest r_bash{"bash", "", "echo hello-babel", session};
  const auto o_bash = RunBabelBlock(r_bash, cancel);
  CHECK(o_bash.exit_code == 0);
  CHECK(o_bash.modify_document);
  CHECK(o_bash.formatted_result == "#+RESULTS:\n#+begin_example\nhello-babel\n#+end_example");

  // Non-zero exit captures stderr + exit trailer.
  BabelRequest r_err{"bash", "", "echo boom >&2; exit 7", session};
  const auto o_err = RunBabelBlock(r_err, cancel);
  CHECK(o_err.exit_code == 7);
  CHECK(o_err.modify_document);
  CHECK(o_err.formatted_result.find("boom") != std::string::npos);
  CHECK(o_err.formatted_result.find("[exit 7]") != std::string::npos);
  CHECK(o_err.notice == "exit 7");

  // Stdout PNG bytes auto-detected via libmagic and saved into session.artifacts/.
  const std::filesystem::path sample_png =
      std::filesystem::path(ORGNESS_SOURCE_DIR) / "examples/demo.artifacts/diagram.png";
  BabelRequest r_png{
      "python3",
      "",
      "import sys; sys.stdout.buffer.write(open('" + sample_png.string() + "', 'rb').read())",
      session};
  const auto o_png = RunBabelBlock(r_png, cancel);
  CHECK(o_png.exit_code == 0);
  REQUIRE(o_png.modify_document);
  CHECK(o_png.formatted_result.starts_with("#+RESULTS:\n[[file:session.artifacts/babel-"));
  CHECK(o_png.formatted_result.ends_with(".png]]"));

  // Explicit :file written via stdout and directly by script.
  BabelRequest r_file_stdout{"bash", ":file out/hello.txt", "printf 'abc'", session};
  const auto o_file_stdout = RunBabelBlock(r_file_stdout, cancel);
  CHECK(o_file_stdout.exit_code == 0);
  CHECK(o_file_stdout.formatted_result == "#+RESULTS:\n[[file:out/hello.txt]]");
  CHECK(std::filesystem::exists(tmp.path / "out/hello.txt"));

  BabelRequest r_file_direct{
      "python3", ":file out/direct.txt",
      "open('out/direct.txt', 'w').write('written-direct')\nprint('ignored')",
      session};
  const auto o_file_direct = RunBabelBlock(r_file_direct, cancel);
  CHECK(o_file_direct.exit_code == 0);
  std::ifstream in(tmp.path / "out/direct.txt");
  std::string content;
  in >> content;
  CHECK(content == "written-direct");

  // Compiled C block.
  BabelRequest r_c{
      "c", "",
      "#include <stdio.h>\nint main(void){ puts(\"c-ok\"); return 0; }",
      session};
  const auto o_c = RunBabelBlock(r_c, cancel);
  CHECK(o_c.exit_code == 0);
  CHECK(o_c.formatted_result == "#+RESULTS:\n#+begin_example\nc-ok\n#+end_example");

  // Async cancellation terminates process group promptly.
  std::atomic<bool> stop{false};
  std::thread killer([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    stop.store(true, std::memory_order_relaxed);
  });
  const auto t0 = std::chrono::steady_clock::now();
  BabelRequest r_sleep{"bash", "", "sleep 10", session};
  const auto o_sleep = RunBabelBlock(r_sleep, stop);
  const auto dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - t0)
                         .count();
  killer.join();
  CHECK(o_sleep.cancelled);
  CHECK_FALSE(o_sleep.modify_document);
  CHECK(dt_ms < 2000);
}
