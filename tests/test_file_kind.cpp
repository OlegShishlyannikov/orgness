#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "test_temp_dir.hpp"
#include "util/file_kind.hpp"

using namespace orgness::util;

namespace {

using TempDir = orgness::test::ScopedTempDir;

void WriteBytes(const std::filesystem::path& p, std::string_view data) {
  std::ofstream out(p, std::ios::binary);
  out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

}  // namespace

TEST_CASE("ProbeFileLink classifies files by magic bytes via libmagic",
          "[util][file_kind]") {
  const std::filesystem::path demo_dir =
      std::filesystem::path(ORGNESS_SOURCE_DIR) / "examples";
  const auto png = ProbeFileLink("file:demo.artifacts/diagram.png", demo_dir);
  CHECK(png.kind == FileKind::Image);
  CHECK(png.mime == "image/png");

  const auto gif = ProbeFileLink("file:demo.artifacts/wave.gif", demo_dir);
  CHECK(gif.kind == FileKind::Image);
  CHECK(gif.mime == "image/gif");

  const auto mp4 = ProbeFileLink("file:demo.artifacts/clip.mp4", demo_dir);
  CHECK(mp4.kind == FileKind::Video);
  CHECK(mp4.mime == "video/mp4");

  TempDir tmp("orgness_test_file_kind");
  // Extensionless copy of PNG and misleadingly named copy of MP4.
  std::filesystem::copy_file(demo_dir / "demo.artifacts/diagram.png",
                             tmp.path / "mystery_image");
  std::filesystem::copy_file(demo_dir / "demo.artifacts/clip.mp4",
                             tmp.path / "not_really.bin");
  std::filesystem::create_symlink(tmp.path / "mystery_image",
                                  tmp.path / "link_to_image");
  WriteBytes(tmp.path / "plain.dat", "Привет, org-mode!\nline two\n");
  WriteBytes(tmp.path / "empty.txt", "");
  WriteBytes(tmp.path / "data.blob", "{\"a\": 1, \"b\": true}\n");
  WriteBytes(tmp.path / "run", "#!/bin/sh\necho ok\n");
  const std::string fake_elf("\x7f""ELF\x02\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00", 16);
  WriteBytes(tmp.path / "binary.txt", fake_elf);
  std::filesystem::create_directories(tmp.path / "subdir");

  CHECK(ProbeFileLink("file:mystery_image", tmp.path).kind == FileKind::Image);
  CHECK(ProbeFileLink("file:link_to_image", tmp.path).kind == FileKind::Image);
  CHECK(ProbeFileLink("file:not_really.bin", tmp.path).kind == FileKind::Video);
  CHECK(ProbeFileLink("file:plain.dat", tmp.path).kind == FileKind::Text);
  CHECK(ProbeFileLink("file:empty.txt", tmp.path).kind == FileKind::Text);
  CHECK(ProbeFileLink("file:data.blob", tmp.path).kind == FileKind::Text);
  CHECK(ProbeFileLink("file:run", tmp.path).kind == FileKind::Text);
  CHECK(ProbeFileLink("file:binary.txt", tmp.path).kind == FileKind::Other);
  CHECK(ProbeFileLink("file:subdir", tmp.path).kind == FileKind::Directory);
  CHECK(ProbeFileLink("file:does_not_exist", tmp.path).kind == FileKind::Missing);
}

TEST_CASE("ResolveFileLinkPath and BuildEditorCommand handle paths safely",
          "[util][file_kind]") {
  CHECK(ResolveFileLinkPath("file:sub/../a.txt", "/tmp/base") ==
        std::filesystem::path("/tmp/base/a.txt"));
  CHECK(ResolveFileLinkPath("file:///etc/hosts", "/tmp/base") ==
        std::filesystem::path("/etc/hosts"));

  CHECK(BuildEditorCommand("/tmp/-weird.txt", "") ==
        std::vector<std::string>{"nano", "--", "/tmp/-weird.txt"});
  CHECK(BuildEditorCommand("/tmp/a b.txt", "emacs -nw") ==
        std::vector<std::string>{"emacs", "-nw", "--", "/tmp/a b.txt"});
  CHECK(BuildEditorCommand("/tmp/a.txt", "\"/opt/my bin/nano\" -w") ==
        std::vector<std::string>{"/opt/my bin/nano", "-w", "--", "/tmp/a.txt"});
}

TEST_CASE("ParseFileLinkTarget, fallback probing, text anchor, and editor jump flags",
          "[util][file_kind][anchor]") {
  const auto plain = ParseFileLinkTarget("file:src/main.cpp");
  CHECK(plain.path_part == "src/main.cpp");
  CHECK(plain.line == 0);
  CHECK(plain.column == 0);
  CHECK(plain.search.empty());

  const auto with_line = ParseFileLinkTarget("file:src/main.cpp::42");
  CHECK(with_line.path_part == "src/main.cpp");
  CHECK(with_line.line == 42);
  CHECK(with_line.column == 0);

  const auto with_col = ParseFileLinkTarget("file:src/main.cpp::42:10");
  CHECK(with_col.path_part == "src/main.cpp");
  CHECK(with_col.line == 42);
  CHECK(with_col.column == 10);

  const auto with_search = ParseFileLinkTarget("file:src/main.cpp::int main()");
  CHECK(with_search.path_part == "src/main.cpp");
  CHECK(with_search.line == 0);
  CHECK(with_search.search == "int main()");

  const auto zero_line = ParseFileLinkTarget("file:src/main.cpp::0");
  CHECK(zero_line.line == 0);
  CHECK(zero_line.search == "0");

  const auto empty_anchor = ParseFileLinkTarget("file:src/main.cpp::");
  CHECK(empty_anchor.path_part == "src/main.cpp");
  CHECK(empty_anchor.line == 0);
  CHECK(empty_anchor.search.empty());

  const auto double_colon_dir = ParseFileLinkTarget("file:dir::v1/a.cpp::7");
  CHECK(double_colon_dir.path_part == "dir::v1/a.cpp");
  CHECK(double_colon_dir.line == 7);

  TempDir base("orgness_test_anchor_base");
  TempDir cwd("orgness_test_anchor_cwd");
  std::filesystem::create_directories(cwd.path / "dir::v1");
  WriteBytes(base.path / "both.txt", "from base\n");
  WriteBytes(cwd.path / "both.txt", "from cwd\n");
  WriteBytes(cwd.path / "dir::v1/a.cpp",
             "alpha\nNEEDLE upper\nneedle exact\nomega\n");

  const auto from_base = ProbeFileLink("file:both.txt", base.path, cwd.path);
  CHECK(from_base.kind == FileKind::Text);
  CHECK(from_base.path == base.path / "both.txt");

  const auto from_cwd =
      ProbeFileLink("file:dir::v1/a.cpp::3:2", base.path, cwd.path);
  CHECK(from_cwd.kind == FileKind::Text);
  CHECK(from_cwd.path == cwd.path / "dir::v1/a.cpp");
  CHECK(from_cwd.line == 3);
  CHECK(from_cwd.column == 2);

  // Exact match wins over earlier case-insensitive hit; otherwise CI fallback applies.
  CHECK(FindTextAnchorLine(from_cwd.path, "needle") == 3);
  CHECK(FindTextAnchorLine(from_cwd.path, "Needle") == 2);
  CHECK(FindTextAnchorLine(from_cwd.path, "absent") == 0);

  CHECK(BuildEditorCommand("/tmp/a.cpp", "nano", 42, 0) ==
        std::vector<std::string>{"nano", "+42", "--", "/tmp/a.cpp"});
  CHECK(BuildEditorCommand("/tmp/a.cpp", "nano", 42, 10) ==
        std::vector<std::string>{"nano", "+42,10", "--", "/tmp/a.cpp"});
  CHECK(BuildEditorCommand("/tmp/a.cpp", "nvim", 42, 0) ==
        std::vector<std::string>{"nvim", "+42", "--", "/tmp/a.cpp"});
  CHECK(BuildEditorCommand("/tmp/a.cpp", "env FOO=1 vim", 42, 10) ==
        std::vector<std::string>{"env", "FOO=1", "vim", "+call cursor(42,10)",
                                 "--", "/tmp/a.cpp"});
  CHECK(BuildEditorCommand("/tmp/a.cpp", "hx", 42, 10) ==
        std::vector<std::string>{"hx", "--", "/tmp/a.cpp:42:10"});
  CHECK(BuildEditorCommand("/tmp/a.cpp", "code --wait", 42, 10) ==
        std::vector<std::string>{"code", "--wait", "--goto", "/tmp/a.cpp:42:10"});
  CHECK(BuildEditorCommand("/tmp/a.cpp", "less", 42, 10) ==
        std::vector<std::string>{"less", "+42", "--", "/tmp/a.cpp"});
}
