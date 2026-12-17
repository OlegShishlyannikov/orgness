#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "test_temp_dir.hpp"

#include "ftxui-kitty/dom/node.hpp"
#include "ftxui-kitty/screen/screen.hpp"
#include "ftxui-kitty/screen/string.hpp"
#include "ftxui-org/code_highlight.hpp"
#include "ftxui-org/latex_unicode.hpp"
#include "ftxui-org/org_view.hpp"
#include "ftxui-org/syntax.hpp"
#include "org/doc_history.hpp"
#include "org/parser.hpp"
#include "org/dialogue.hpp"

using namespace ftxui_org;

namespace {

constexpr const char* kSampleOrg =
    "**** ASSISTANT Sample node :dev:org:\n"
    ":PROPERTIES:\n"
    ":ID: n-42\n"
    ":MODEL: claude\n"
    ":END:\n"
    ":THINKING:\n"
    "step one\n"
    "step two\n"
    ":END:\n"
    "\n"
    "See [[id:n-01]] and [[file:a/b.txt][file link]] and https://example.com.\n"
    "- [ ] first task\n"
    "  nested line under first task\n"
    "- [X] done task\n"
    "\n"
    "#+begin_src cpp\n"
    "int answer() { return 42; }\n"
    "#+end_src\n"
    "\n"
    "#+begin_diff\n"
    "-old\n"
    "+new\n"
    "@@ -1 +1 @@\n"
    "#+end_diff\n";

bool HasHighlight(const OrgSnapshot& snap, HighlightKind kind) {
  return std::any_of(snap.highlights.begin(), snap.highlights.end(),
                     [&](const HighlightSpan& h) { return h.kind == kind; });
}

}  // namespace

TEST_CASE("OrgSyntax indexes folds, links, checkboxes, blocks, and highlights",
          "[ftxui-org][syntax]") {
  OrgSyntax syntax;
  const OrgSnapshot& snap = syntax.Parse(kSampleOrg);

  auto has_fold = [&](FoldKind kind, int start_line) {
    return std::any_of(snap.folds.begin(), snap.folds.end(),
                       [&](const FoldRegion& f) {
                         return f.kind == kind && f.start_line == start_line;
                       });
  };
  CHECK(has_fold(FoldKind::Section, 0));
  CHECK(has_fold(FoldKind::PropertyDrawer, 1));
  CHECK(has_fold(FoldKind::Drawer, 5));
  CHECK(has_fold(FoldKind::ListItem, 11));
  CHECK(has_fold(FoldKind::Block, 15));
  CHECK(has_fold(FoldKind::Block, 19));

  REQUIRE(snap.links.size() == 3);
  CHECK(snap.links[0].kind == LinkKind::Id);
  CHECK(snap.links[0].target == "id:n-01");
  CHECK(snap.links[1].kind == LinkKind::File);
  CHECK(snap.links[1].target == "file:a/b.txt");
  CHECK(snap.links[1].label == "file link");
  CHECK(snap.links[2].kind == LinkKind::Url);
  CHECK(snap.links[2].target == "https://example.com");

  REQUIRE(snap.checkboxes.size() == 2);
  CHECK(snap.checkboxes[0].state == ' ');
  CHECK(snap.checkboxes[1].state == 'X');

  REQUIRE(snap.blocks.size() == 2);
  CHECK(snap.blocks[0].block_type == "src");
  CHECK(snap.blocks[0].language == "cpp");
  CHECK(snap.BlockContent(snap.blocks[0]) == "int answer() { return 42; }");
  CHECK(snap.blocks[1].block_type == "diff");

  CHECK(HasHighlight(snap, HighlightKind::Headline4));
  CHECK(HasHighlight(snap, HighlightKind::Tag));
  CHECK(HasHighlight(snap, HighlightKind::ThinkingBody));
  CHECK(HasHighlight(snap, HighlightKind::DiffAdd));
  CHECK(HasHighlight(snap, HighlightKind::DiffDel));
  CHECK(HasHighlight(snap, HighlightKind::DiffHunk));
  CHECK(HasHighlight(snap, HighlightKind::Link));
  CHECK(HasHighlight(snap, HighlightKind::Checkbox));
}

TEST_CASE("OrgViewModel folds locally, activates checkbox/link, and copies block",
          "[ftxui-org][view]") {
  OrgViewModel view;
  view.SetSource(kSampleOrg);

  // Properties and THINKING start folded by default.
  CHECK(view.IsLineFolded(1));
  CHECK(view.IsLineFolded(5));
  CHECK_FALSE(view.IsLineFolded(15));

  // Unfold :PROPERTIES: on source line 1 via cursor.
  view.MoveCursor(1, 80, 30);
  CHECK(view.CursorSourceLine() == 1);
  CHECK(view.ToggleFoldAtCursor());
  CHECK_FALSE(view.IsLineFolded(1));

  // Toggle fold while cursor sits on the interior line of #+begin_src cpp (line 16).
  const auto& rows = view.Rows(80);
  int cpp_body_vrow = -1;
  int link_vrow = -1;
  int cb_vrow = -1;
  for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
    if (rows[static_cast<size_t>(i)].source_line == 16) cpp_body_vrow = i;
    if (rows[static_cast<size_t>(i)].source_line == 10) link_vrow = i;
    if (rows[static_cast<size_t>(i)].source_line == 11) cb_vrow = i;
  }
  REQUIRE(cpp_body_vrow >= 0);
  REQUIRE(link_vrow >= 0);
  REQUIRE(cb_vrow >= 0);

  std::string copied;
  std::string followed;
  OrgViewCallbacks cb;
  cb.on_copy_block = [&](const CodeBlockSpan&, const std::string& content) {
    copied = content;
  };
  cb.on_follow_link = [&](const LinkSpan& link) { followed = link.target; };

  view.SelectVisualRow(cpp_body_vrow, 80);
  CHECK(view.CopyBlockAtCursor(cb));
  CHECK(copied == "int answer() { return 42; }");
  CHECK(view.ToggleFoldAtCursor());
  CHECK(view.IsLineFolded(15));
  CHECK(view.CursorSourceLine() == 15);

  // Link hit-test by visual column (offset by compact org-indent prefix) and activation.
  const int indent = rows[static_cast<size_t>(link_vrow)].indent_cols;
  CHECK(indent == 2);
  CHECK_FALSE(view.LinkAtVisualPos(link_vrow, 0, 80).has_value());
  const auto hit = view.LinkAtVisualPos(link_vrow, indent + 6, 80);
  REQUIRE(hit.has_value());
  CHECK(hit->target == "id:n-01");
  view.SelectVisualRow(link_vrow, 80);
  CHECK(view.ActivateAtCursor(cb));
  CHECK(followed == "id:n-01");

  // Default in-place incremental toggle when on_toggle_checkbox is unset.
  view.SelectVisualRow(cb_vrow, 80);
  CHECK(view.ActivateAtCursor(cb));
  CHECK(view.Snapshot().checkboxes[0].state == 'X');
  CHECK(view.ActivateAtCursor(cb));
  CHECK(view.Snapshot().checkboxes[0].state == ' ');
}

TEST_CASE("OrgViewModel wraps long Cyrillic, tabs, and unspaced tokens cleanly",
          "[ftxui-org][wrap]") {
  OrgViewModel view;
  view.SetSource(
      "Однопроходный парсер заголовков\n"
      "  https://example.com/very/long/path\n"
      "\tabcdefghij\n",
      /*apply_default_folds=*/false);

  const auto& rows = view.Rows(14);
  const std::string& src = view.Snapshot().source;
  REQUIRE(rows.size() >= 7);
  for (const auto& r : rows) {
    const std::string_view slice =
        std::string_view(src).substr(r.byte_start, r.byte_end - r.byte_start);
    if (slice.find('\t') == std::string_view::npos) {
      CHECK(ftxui::string_width(std::string(slice)) <= 14);
    }
  }
  // Clicking the wrapped URL still resolves to the LinkSpan.
  const auto url_hit = view.LinkAtVisualPos(3, 2, 14);
  REQUIRE(url_hit.has_value());
  CHECK(url_hit->kind == LinkKind::Url);
}

TEST_CASE("OrgDocument::NodeRawSlice works on merge fixture and optional demo.org",
          "[org][ftxui-org]") {
  const auto fixture = orgness::org::ParseOrg(
      "* USER Root\n"
      ":PROPERTIES:\n"
      ":ID: n-01\n"
      ":END:\n"
      "** ASSISTANT Reply\n"
      ":PROPERTIES:\n"
      ":ID: n-02\n"
      ":END:\n"
      "*** TOOL grep\n"
      ":PROPERTIES:\n"
      ":ID: n-03\n"
      ":END:\n"
      "*** USER Branch A\n"
      ":PROPERTIES:\n"
      ":ID: n-04a\n"
      ":END:\n"
      "* MERGE Synthesis\n"
      ":PROPERTIES:\n"
      ":ID: n-05\n"
      ":MERGE_FROM: n-04a n-02\n"
      ":END:\n"
      "Merged [[id:n-04a]]\n"
      "** ASSISTANT Merged\n"
      ":PROPERTIES:\n"
      ":ID: n-07\n"
      ":END:\n");
  const auto* n05 = fixture.Find("n-05");
  REQUIRE(n05 != nullptr);
  const std::string_view slice = fixture.NodeRawSlice(*n05);
  CHECK(slice.starts_with("* MERGE "));
  CHECK(slice.find("[[id:n-04a]]") != std::string_view::npos);
  CHECK(slice.find("** ASSISTANT") == std::string_view::npos);
  CHECK(fixture.Find("n-02")->collapsed);

  const std::filesystem::path demo =
      std::filesystem::path(ORGNESS_SOURCE_DIR) / "examples" / "demo.org";
  if (std::filesystem::exists(demo)) {
    auto parsed = orgness::org::ParseOrgFile(demo);
    REQUIRE(parsed.document.has_value());
    if (const auto* demo_n05 = parsed.document->Find("n-05")) {
      const std::string_view demo_slice = parsed.document->NodeRawSlice(*demo_n05);
      CHECK(demo_slice.starts_with("* MERGE "));
    }
  }
}

TEST_CASE("OrgViewModel SetChildSectionsFolded keeps root open and collapses children",
          "[ftxui-org][view]") {
  OrgViewModel view;
  view.SetSource(
      "* USER Root\n"
      "Root body\n"
      "\n"
      "** ASSISTANT Child A\n"
      "Hidden child A body\n"
      "\n"
      "*** USER Grandchild\n"
      "Hidden grandchild body\n");
  view.SetChildSectionsFolded(true);

  CHECK_FALSE(view.IsLineFolded(0));
  CHECK(view.IsLineFolded(3));
  CHECK(view.IsLineFolded(6));

  // Unfolding Child A exposes its body and the still-folded Grandchild header.
  REQUIRE(view.ToggleFoldAtLine(3));
  CHECK_FALSE(view.IsLineFolded(3));
  CHECK(view.IsLineFolded(6));

  // Hidden grandchild line resolves to its closest visible folded ancestor.
  const auto hidden_hit = view.FindVisibleRowForLine(7, 80);
  REQUIRE(hidden_hit.has_value());
  CHECK(hidden_hit->via_ancestor);
  CHECK(view.Rows(80)[static_cast<size_t>(hidden_hit->visual_row)].source_line == 6);

  // RevealAndJumpToByte unfolds enclosing section and moves cursor onto target.
  const uint32_t grand_body_byte = view.Snapshot().line_starts[7];
  REQUIRE(view.RevealAndJumpToByte(grand_body_byte, 80, 20));
  CHECK_FALSE(view.IsLineFolded(6));
  CHECK(view.CursorSourceLine() == 7);
}

TEST_CASE("OrgDocument child, sibling, merge, rename, tag, and atomic save",
          "[org][mutate]") {
  using namespace orgness::org;
  OrgDocument doc = ParseOrg(
      "#+TITLE: Branch test\n"
      "\n"
      "* USER Root\n"
      ":PROPERTIES:\n"
      ":ID: r1\n"
      ":END:\n"
      "Hello\n"
      "\n"
      "* Note without id\n"
      "Keep verbatim | a | b |\n");

  const std::string c1 = AddChildNode(doc, "r1", NodeKind::User, "Branch one");
  REQUIRE(!c1.empty());
  const std::string c2 = AddSiblingNode(doc, c1, NodeKind::User, "Branch two");
  REQUIRE(!c2.empty());
  CHECK(doc.Find(c1)->level == 2);
  CHECK(doc.Find(c2)->level == 2);
  CHECK(doc.Find("r1")->children == std::vector<std::string>{c1, c2});

  const std::string unid = doc.root_ids[1];
  const std::string m1 = AddMergeNode(doc, {c1, unid}, "Join both");
  REQUIRE(!m1.empty());
  CHECK(doc.Find(m1)->kind == NodeKind::Merge);
  CHECK(GetMergeParents(*doc.Find(m1)).size() == 2);
  CHECK(doc.raw_source.find("Keep verbatim | a | b |") != std::string::npos);

  REQUIRE(RenameNode(doc, c2, "Branch two renamed"));
  REQUIRE(ToggleNodeTag(doc, c2, "noexport"));

  // Re-parsing serialized raw_source preserves full structure.
  const OrgDocument reparsed = ParseOrg(doc.raw_source);
  CHECK(reparsed.Find(c1)->title == "Branch one");
  CHECK(reparsed.Find(c2)->title == "Branch two renamed");
  CHECK(HasTag(*reparsed.Find(c2), "noexport"));
  CHECK(GetMergeParents(*reparsed.Find(m1)).size() == 2);

  // Atomic save & external modification conflict check.
  orgness::test::ScopedTempDir tmp_dir("ftxui_org_save");
  const auto target = tmp_dir.path / "session.org";

  const auto r1 = SaveOrgAtomic(target, doc.raw_source, "");
  CHECK(r1.status == SaveStatus::Ok);

  const auto conflict = SaveOrgAtomic(target, "new text\n", "stale snapshot");
  CHECK(conflict.status == SaveStatus::ExternalConflict);

  const auto forced = SaveOrgAtomic(target, "new text\n", "stale snapshot", true);
  CHECK(forced.status == SaveStatus::Ok);
}

TEST_CASE("Tree-sitter highlights all installed system src block languages",
          "[ftxui-org][highlight]") {
  struct Sample {
    const char* lang;
    const char* code;
    HighlightKind expected;
  };
  const std::vector<Sample> samples = {
      {"bash", "# comment\necho \"hi\"\n", HighlightKind::CodeString},
      {"c", "int main(void) { return 0; }\n", HighlightKind::CodeKeyword},
      {"cmake", "project(demo LANGUAGES CXX)\n", HighlightKind::CodeFunction},
      {"cpp", "constexpr int x = 42; // ok\n", HighlightKind::CodeKeyword},
      {"html", "<div class=\"box\">hi</div>\n", HighlightKind::CodeTag},
      {"js", "const n = 42; console.log('hi');\n", HighlightKind::CodeNumber},
      {"json", "{\"key\": \"val\", \"n\": 3}\n", HighlightKind::CodeProperty},
      {"md", "# Heading\n", HighlightKind::Headline1},
      {"r", "f <- function(x) { return(x + 1) }\n", HighlightKind::CodeKeyword},
      {"rust", "pub fn add(a: i32) -> i32 { a }\n", HighlightKind::CodeKeyword},
      {"toml", "name = \"orgness\"\ncount = 7\n", HighlightKind::CodeProperty},
      {"tsx", "const el = <Card title=\"x\" />;\n", HighlightKind::CodeTag},
      {"ts", "interface User { id: number }\n", HighlightKind::CodeKeyword},
  };

  OrgSyntax syntax;
  for (const auto& s : samples) {
    INFO("language: " << s.lang);
    const auto st = ProbeCodeLanguage(s.lang);
    CHECK(st.loaded);
    CHECK(st.has_query);
    const std::string doc =
        std::string("* Code\n#+begin_src ") + s.lang + "\n" + s.code + "#+end_src\n";
    const OrgSnapshot& snap = syntax.Parse(doc);
    CHECK(HasHighlight(snap, s.expected));
  }

  // Unknown language stays gracefully highlighted as plain CodeBody.
  CHECK_FALSE(ProbeCodeLanguage("nonexistent_lang_xyz").loaded);
  CHECK_FALSE(ProbeCodeLanguage("../escape").loaded);
  const OrgSnapshot& unknown =
      syntax.Parse("* X\n#+begin_src nonexistent_lang_xyz\nfoo\n#+end_src\n");
  CHECK(HasHighlight(unknown, HighlightKind::CodeBody));
}

TEST_CASE("OrgViewModel does not stretch single-segment link underline across row",
          "[ftxui-org]") {
  const std::string link = "[[file:demo.artifacts/wave.gif]]";
  OrgViewModel model;
  model.SetSource(link + "\n" + link + "\n");

  ftxui::Element el = model.Render(80, 3, /*focused=*/true);
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(80),
                                      ftxui::Dimension::Fixed(3));
  ftxui::Render(screen, el);

  const int vis_n = static_cast<int>(link.size()) - 4;
  for (int y : {0, 1}) {
    // In view mode both cursor and non-cursor rows conceal outer [[...]].
    CHECK(screen.PixelAt(0, y).underlined);
    CHECK(screen.PixelAt(vis_n - 1, y).underlined);
    CHECK_FALSE(screen.PixelAt(vis_n, y).underlined);
    CHECK_FALSE(screen.PixelAt(79, y).underlined);
  }
  CHECK(screen.PixelAt(79, 0).background_color == ftxui::Color::RGB(38, 42, 52));
}

TEST_CASE("OrgViewModel MoveToAdjacentHeading jumps across visible headings only",
          "[ftxui-org]") {
  const std::string doc =
      "#+TITLE: Nav\n"           // 0
      "\n"                       // 1
      "* First\n"                // 2
      "body line\n"              // 3
      "#+begin_src md\n"         // 4
      "# Not an org heading\n"   // 5
      "#+end_src\n"              // 6
      "** Folded parent\n"       // 7
      "*** Hidden child\n"       // 8
      "**** Leaf A\n"            // 9
      "***** Leaf B\n";          // 10
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  REQUIRE(model.ToggleFoldAtLine(7));

  CHECK_FALSE(model.MoveToAdjacentHeading(-1, 80, 20));
  CHECK(model.CursorSourceLine() == 0);

  CHECK(model.MoveToAdjacentHeading(1, 80, 20));
  CHECK(model.CursorSourceLine() == 2);

  // Move into body and make sure Ctrl+Down skips the markdown "# ..." heading.
  model.MoveCursor(1, 80, 20);
  CHECK(model.CursorSourceLine() == 3);
  CHECK(model.MoveToAdjacentHeading(1, 80, 20));
  CHECK(model.CursorSourceLine() == 7);

  // Hidden child (line 8) and deeper descendants inside folded parent (line 7)
  // are skipped automatically.
  CHECK_FALSE(model.MoveToAdjacentHeading(1, 80, 20));
  CHECK(model.CursorSourceLine() == 7);

  // Unfold and verify consecutive empty leaf headings are both visited.
  REQUIRE(model.ToggleFoldAtLine(7));
  CHECK(model.MoveToAdjacentHeading(1, 80, 20));
  CHECK(model.CursorSourceLine() == 8);
  CHECK(model.MoveToAdjacentHeading(1, 80, 20));
  CHECK(model.CursorSourceLine() == 9);
  CHECK(model.MoveToAdjacentHeading(1, 80, 20));
  CHECK(model.CursorSourceLine() == 10);
  CHECK_FALSE(model.MoveToAdjacentHeading(1, 80, 20));

  CHECK(model.MoveToAdjacentHeading(-1, 80, 20));
  CHECK(model.CursorSourceLine() == 9);
  CHECK(model.MoveToAdjacentHeading(-1, 80, 20));
  CHECK(model.CursorSourceLine() == 8);
}

TEST_CASE("OrgViewModel highlights active link and cycles multiple links on line",
          "[ftxui-org]") {
  const std::string doc =
      "See [[id:a]] and [[id:b]] here\n"
      "- [ ] check [[id:c]]\n";
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);

  const auto active_bg = ftxui::Color::RGB(0, 180, 195);
  const auto row_bg = ftxui::Color::RGB(38, 42, 52);
  auto render = [&]() {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                        ftxui::Dimension::Fixed(3));
    ftxui::Render(screen, model.Render(60, 3, /*focused=*/true));
    return screen;
  };

  // Concealed: "See id:a and id:b here" -> id:a (col 4..7), id:b (col 13..16).
  auto s1 = render();
  CHECK(s1.PixelAt(4, 0).background_color == active_bg);
  CHECK(s1.PixelAt(13, 0).background_color == row_bg);
  CHECK_FALSE(s1.PixelAt(12, 1).background_color == active_bg);
  CHECK_FALSE(model.CycleLinkAtCursor(-1, 60, 3));

  std::string followed;
  OrgViewCallbacks cb;
  cb.on_follow_link = [&](const LinkSpan& link) { followed = link.target; };
  REQUIRE(model.ActivateAtCursor(cb));
  CHECK(followed == "id:a");

  // Cycle right to second link.
  REQUIRE(model.CycleLinkAtCursor(1, 60, 3));
  CHECK_FALSE(model.CycleLinkAtCursor(1, 60, 3));
  auto s2 = render();
  CHECK(s2.PixelAt(4, 0).background_color == row_bg);
  CHECK(s2.PixelAt(13, 0).background_color == active_bg);
  REQUIRE(model.ActivateAtCursor(cb));
  CHECK(followed == "id:b");

  // Cycle back left to first link, then right again so line change tests reset.
  REQUIRE(model.CycleLinkAtCursor(-1, 60, 3));
  REQUIRE(model.SelectedLinkAtCursor().has_value());
  CHECK(model.SelectedLinkAtCursor()->target == "id:a");
  REQUIRE(model.CycleLinkAtCursor(1, 60, 3));
  CHECK(model.SelectedLinkAtCursor()->target == "id:b");

  // Move to line 1 (checkbox + link): Enter follows link, Space helper toggles box.
  model.MoveCursor(1, 60, 3);
  CHECK_FALSE(model.CycleLinkAtCursor(1, 60, 3));
  REQUIRE(model.ActivateAtCursor(cb));
  CHECK(followed == "id:c");
  REQUIRE(model.ToggleCheckboxAtCursor(cb));
  CHECK(model.Snapshot().checkboxes[0].state == 'X');

  // Returning to line 0 defaults back to the first link.
  model.MoveCursor(-1, 60, 3);
  REQUIRE(model.SelectedLinkAtCursor().has_value());
  CHECK(model.SelectedLinkAtCursor()->target == "id:a");
}

TEST_CASE("OrgViewModel org-indent-mode indents blocks with guides and collapses stars",
          "[ftxui-org]") {
  const std::string doc =
      "#+TITLE: T\n"   // 0: preamble, 0 guides
      "\n"             // 1: blank in preamble, 0 guides
      "* H1\n"         // 2: level 1 heading, 0 guides
      "body 1\n"       // 3: level 1 body, 1 guide
      "\n"             // 4: blank inside H1 before paragraph, 1 guide
      "body 1b\n"      // 5: level 1 body, 1 guide
      "** H2\n"        // 6: level 2 heading, 1 guide, keeps "**"
      "body 2\n"       // 7: level 2 body, 2 guides
      "\n"             // 8: blank before sibling H2b, 1 guide
      "** H2b\n"       // 9: level 2 heading, 1 guide
      "\n"             // 10: blank before top-level H1b, 0 guides
      "* H1b\n"        // 11: level 1 heading, 0 guides
      "tail\n"         // 12: level 1 body, 1 guide
      "\n";            // 13: trailing blank at EOF, 0 guides
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(15));
  ftxui::Render(screen, model.Render(60, 15, /*focused=*/false));

  CHECK(screen.PixelAt(0, 0).character == "#");
  CHECK(screen.PixelAt(0, 2).character == "*");
  CHECK(screen.PixelAt(0, 3).character == "┃");
  CHECK(screen.PixelAt(2, 3).character == "b");
  CHECK(screen.PixelAt(0, 4).character == "┃");
  CHECK(screen.PixelAt(0, 6).character == "┃");
  CHECK(screen.PixelAt(2, 6).character == "*");
  CHECK(screen.PixelAt(3, 6).character == " ");
  CHECK(screen.PixelAt(4, 6).character == "H");
  CHECK(screen.PixelAt(0, 7).character == "┃");
  CHECK(screen.PixelAt(2, 7).character == "┃");
  CHECK(screen.PixelAt(4, 7).character == "b");
  CHECK(screen.PixelAt(0, 7).foreground_color !=
        screen.PixelAt(2, 7).foreground_color);
  auto is_blank = [&](int x, int y) {
    const std::string& ch = screen.PixelAt(x, y).character;
    return ch.empty() || ch == " ";
  };
  CHECK(screen.PixelAt(0, 8).character == "┃");
  CHECK(is_blank(2, 8));
  CHECK(is_blank(0, 10));
  CHECK(screen.PixelAt(0, 11).character == "*");
  CHECK(screen.PixelAt(0, 12).character == "┃");
  CHECK(is_blank(0, 13));
}

TEST_CASE("OrgDocument editable body updates preserve properties and block LLM nodes",
          "[org][edit]") {
  using namespace orgness::org;
  CHECK(IsNodeEditable(NodeKind::System));
  CHECK(IsNodeEditable(NodeKind::User));
  CHECK(IsNodeEditable(NodeKind::Merge));
  CHECK(IsNodeEditable(NodeKind::Raw));
  CHECK_FALSE(IsNodeEditable(NodeKind::Assistant));
  CHECK_FALSE(IsNodeEditable(NodeKind::Step));
  CHECK_FALSE(IsNodeEditable(NodeKind::Tool));

  OrgDocument doc = ParseOrg(
      "* USER Prompt\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Old line\n"
      "\n"
      "** ASSISTANT Reply\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n"
      "Model output\n"
      "\n"
      "* USER Empty\n"
      ":PROPERTIES:\n"
      ":ID: u2\n"
      ":END:\n");

  const std::string before = doc.raw_source;
  CHECK_FALSE(SetNodeRawBody(doc, "a1", "Hacked reply"));
  CHECK(doc.raw_source == before);

  REQUIRE(SetNodeRawBody(
      doc, "u1", "New line\n* fake heading\n,* keep once\n*bold*\n"));
  CHECK(GetProperty(*doc.Find("u1"), "ID") == "u1");
  CHECK(GetNodeRawBody(doc, "u1") ==
        "New line\n,* fake heading\n,* keep once\n*bold*");
  CHECK(doc.Find("u1")->body == "New line\n* fake heading\n* keep once\n*bold*");

  const OrgDocument reparsed = ParseOrg(doc.raw_source);
  REQUIRE(reparsed.Find("a1") != nullptr);
  CHECK(reparsed.Find("a1")->body == "Model output");
  CHECK(reparsed.Find("u1")->children == std::vector<std::string>{"a1"});

  REQUIRE(SetNodeRawBody(doc, "u2", "First body"));
  CHECK(GetNodeRawBody(doc, "u2") == "First body");
  REQUIRE(SetNodeRawBody(doc, "u2", "\n"));
  CHECK(GetNodeRawBody(doc, "u2").empty());
}

TEST_CASE("OrgViewModel inline edit handles UTF-8, bounds, caret, and fold shift",
          "[ftxui-org][edit]") {
  const std::string doc =
      "* USER Edit me\n"
      "ab\n"
      "* ASSISTANT Below\n"
      "hidden body\n";
  const uint32_t body_start = static_cast<uint32_t>(doc.find("ab"));
  const uint32_t body_end = body_start + 2;

  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  REQUIRE(model.ToggleFoldAtLine(2));  // fold "* ASSISTANT Below"
  REQUIRE(model.BeginInlineEdit(body_start, body_end, body_end, 60, 10));

  // Insert Cyrillic and newline; the folded heading below shifts from line 2 to 3.
  model.HandleEditEvent(ftxui::Event::Return, 60, 10);
  model.HandleEditEvent(ftxui::Event::Character("П"), 60, 10);
  model.HandleEditEvent(ftxui::Event::Character("р"), 60, 10);
  model.HandleEditEvent(ftxui::Event::Character("и"), 60, 10);
  model.HandleEditEvent(ftxui::Event::Backspace, 60, 10);
  CHECK(model.EditedText() == "ab\nПр");
  CHECK(model.IsLineFolded(3));

  // Render caret at end of "ab\nПр" (col 0..1 is "┃ ", col 2='П', col 3='р', col 4=caret).
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(10));
  ftxui::Render(screen, model.Render(60, 10, /*focused=*/true));
  CHECK(screen.PixelAt(4, 2).inverted);

  // Down cannot leave the editable body into "* ASSISTANT Below".
  model.HandleEditEvent(ftxui::Event::ArrowDown, 60, 10);
  CHECK(model.CursorSourceLine() == 2);

  // Up goes to "ab", and another Up cannot enter "* USER Edit me".
  model.HandleEditEvent(ftxui::Event::ArrowUp, 60, 10);
  CHECK(model.CursorSourceLine() == 1);
  model.HandleEditEvent(ftxui::Event::ArrowUp, 60, 10);
  CHECK(model.CursorSourceLine() == 1);

  // Backspace past edit_start is ignored.
  model.HandleEditEvent(ftxui::Event::Home, 60, 10);
  model.HandleEditEvent(ftxui::Event::Backspace, 60, 10);
  CHECK(model.EditedText() == "ab\nПр");

  model.EndInlineEdit();
  CHECK_FALSE(model.IsEditing());
}

TEST_CASE("OrgViewModel inline edit keeps guide on trailing newline, Ctrl+Up/Down, PgUp/PgDn, and gray readonly bar",
          "[ftxui-org][edit]") {
  const std::string doc =
      "* USER Editable\n"      // 0
      "line 1\n"               // 1
      "line 2\n"               // 2
      "\n"                     // 3 (blank)
      "line 4\n"               // 4
      "line 5\n"               // 5
      "line 6\n"               // 6
      "\n"                     // 7 (separator)
      "** ASSISTANT Reply\n"   // 8 (readonly)
      "model line\n";          // 9
  const uint32_t body_start = static_cast<uint32_t>(doc.find("line 1"));
  const uint32_t body_end = static_cast<uint32_t>(doc.find("line 6")) + 6;

  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  model.SetReadonlyHeadlineLines({8});
  REQUIRE(model.BeginInlineEdit(body_start, body_end, body_end, 60, 5));

  // Bug 1: pressing Enter at end of block keeps the vertical guide and places
  // the caret inside the indented column (col 2), not col 0.
  model.HandleEditEvent(ftxui::Event::Return, 60, 5);
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(12));
  model.SetScrollY(0, 60, 12);
  ftxui::Render(screen, model.Render(60, 12, /*focused=*/true));
  CHECK(screen.PixelAt(0, 7).character == "┃");
  CHECK(screen.PixelAt(2, 7).inverted);

  // Readonly section guide (col 2 on line 10 after inserted newline) is gray,
  // while its editable parent guide (col 0) stays CyanLight.
  CHECK(screen.PixelAt(0, 10).foreground_color == ftxui::Color::CyanLight);
  CHECK(screen.PixelAt(2, 10).foreground_color ==
        ftxui::Color::RGB(140, 146, 158));

  // Remove the trailing newline again.
  model.HandleEditEvent(ftxui::Event::Backspace, 60, 5);
  CHECK(model.CursorSourceLine() == 6);

  // Feature 2: Ctrl+Up jumps to nearest blank line (3), then start of block (1).
  CHECK(model.HandleEditEvent(ftxui::Event::ArrowUpCtrl, 60, 5));
  CHECK(model.CursorSourceLine() == 3);
  CHECK(model.HandleEditEvent(ftxui::Event::ArrowUpCtrl, 60, 5));
  CHECK(model.CursorSourceLine() == 1);
  CHECK(model.CaretByte() == body_start);

  // Ctrl+Down jumps to blank line (3), then end of block (6).
  CHECK(model.HandleEditEvent(ftxui::Event::ArrowDownCtrl, 60, 5));
  CHECK(model.CursorSourceLine() == 3);
  CHECK(model.HandleEditEvent(ftxui::Event::ArrowDownCtrl, 60, 5));
  CHECK(model.CursorSourceLine() == 6);
  CHECK(model.CaretByte() == body_end);

  // Feature 3: PgUp/PgDn clamp strictly inside the editable block.
  CHECK(model.HandleEditEvent(ftxui::Event::PageUp, 60, 5));
  CHECK(model.CursorSourceLine() == 3);
  CHECK(model.HandleEditEvent(ftxui::Event::PageUp, 60, 5));
  CHECK(model.CursorSourceLine() == 1);
  CHECK(model.HandleEditEvent(ftxui::Event::PageDown, 60, 5));
  CHECK(model.CursorSourceLine() == 4);
  CHECK(model.HandleEditEvent(ftxui::Event::PageDown, 60, 5));
  CHECK(model.CursorSourceLine() == 6);

  // Feature 4: ArrowDown past the end of the block returns false so caller can
  // commit and exit inline edit mode onto the line below without a caret.
  CHECK_FALSE(model.HandleEditEvent(ftxui::Event::ArrowDown, 60, 5));
}

TEST_CASE("OrgViewModel inline selection, line ops, copy, cut, paste, and drag clamp",
          "[ftxui-org][edit][selection]") {
  const std::string doc =
      "* USER Block\n"
      "alpha beta\n"
      "привет мир\n"
      "third line\n"
      "* ASSISTANT Tail\n"
      "untouched\n";
  const uint32_t s = static_cast<uint32_t>(doc.find("alpha"));
  const uint32_t e = static_cast<uint32_t>(doc.find("third line")) + 10;

  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  REQUIRE(model.BeginInlineEdit(s, e, s, 60, 10));

  // Shift+Right and Ctrl+Shift+Right extend selection within block.
  model.HandleEditEvent(ftxui::Event::Special("\x1b[1;6C"), 60, 10);
  CHECK(model.HasSelection());
  CHECK(model.SelectedText() == "alpha");

  // Selection renders with blue fill (RGB(52, 86, 128)), caret inverted at col 7.
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(8));
  ftxui::Render(screen, model.Render(60, 8, /*focused=*/true));
  CHECK(screen.PixelAt(2, 1).background_color == ftxui::Color::RGB(52, 86, 128));
  CHECK(screen.PixelAt(7, 1).inverted);

  // Bare ArrowRight collapses selection to its high endpoint.
  model.HandleEditEvent(ftxui::Event::ArrowRight, 60, 10);
  CHECK_FALSE(model.HasSelection());
  CHECK(model.CaretByte() == s + 5);

  // Ctrl+L selects current line with newline; second Ctrl+L extends to Cyrillic line.
  model.HandleEditEvent(ftxui::Event::CtrlL, 60, 10);
  CHECK(model.SelectedText() == "alpha beta\n");
  model.HandleEditEvent(ftxui::Event::CtrlL, 60, 10);
  CHECK(model.SelectedText() == "alpha beta\nпривет мир\n");

  // Cut removes selected lines; paste with CRLF normalizes newlines.
  const std::string cut = model.CutSelectionOrLine(60, 10);
  CHECK(cut == "alpha beta\nпривет мир\n");
  CHECK(model.EditedText() == "third line");

  model.HandleEditEvent(ftxui::Event::CtrlA, 60, 10);
  CHECK(model.SelectedText() == "third line");
  model.InsertTextAtCaret("one\r\ntwo\rthree", 60, 10);
  CHECK_FALSE(model.HasSelection());
  CHECK(model.EditedText() == "one\ntwo\nthree");

  // Without selection, Copy/Cut operate on the current line ("three", last line).
  CHECK(model.CopySelectionOrLine() == "three");
  CHECK(model.CutSelectionOrLine(60, 10) == "three\n");
  CHECK(model.EditedText() == "one\ntwo");

  // Mouse drag extended above/below block clamps strictly to [edit_start, edit_end].
  REQUIRE(model.MoveCaretToVisualPos(1, 2, 60, /*extend_selection=*/false));
  REQUIRE(model.MoveCaretToVisualPos(99, 50, 60, /*extend_selection=*/true,
                                     /*clamp_to_edit=*/true));
  CHECK(model.SelectedText() == "one\ntwo");

  // Typing a character replaces the whole selection.
  model.HandleEditEvent(ftxui::Event::Character("Z"), 60, 10);
  CHECK(model.EditedText() == "Z");
}

TEST_CASE("OrgViewModel inline undo and redo coalesce words and restore selections",
          "[ftxui-org][edit][undo]") {
  const std::string doc = "* USER Notes\nbase\n";
  const uint32_t s = static_cast<uint32_t>(doc.find("base"));
  const uint32_t e = s + 4;

  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  REQUIRE(model.BeginInlineEdit(s, e, e, 60, 10));
  CHECK_FALSE(model.Undo(60, 10));

  for (const char* ch : {" ", "П", "р", "и"}) {
    model.HandleEditEvent(ftxui::Event::Character(ch), 60, 10);
  }
  CHECK(model.EditedText() == "base При");

  // Ctrl+Z undoes coalesced word "При", then space " ".
  model.HandleEditEvent(ftxui::Event::CtrlZ, 60, 10);
  CHECK(model.EditedText() == "base ");
  model.HandleEditEvent(ftxui::Event::CtrlZ, 60, 10);
  CHECK(model.EditedText() == "base");

  // Ctrl+U redoes space, then "При".
  model.HandleEditEvent(ftxui::Event::CtrlU, 60, 10);
  CHECK(model.EditedText() == "base ");
  model.HandleEditEvent(ftxui::Event::CtrlU, 60, 10);
  CHECK(model.EditedText() == "base При");

  // New edit replacing selection clears redo stack; undo restores both text and selection.
  model.HandleEditEvent(ftxui::Event::CtrlA, 60, 10);
  model.HandleEditEvent(ftxui::Event::Character("!"), 60, 10);
  CHECK(model.EditedText() == "!");
  CHECK_FALSE(model.Redo(60, 10));

  model.HandleEditEvent(ftxui::Event::CtrlZ, 60, 10);
  CHECK(model.EditedText() == "base При");
  CHECK(model.SelectedText() == "base При");

  // Cut and undo/redo round-trip.
  CHECK(model.CutSelectionOrLine(60, 10) == "base При");
  CHECK(model.EditedText().empty());
  model.HandleEditEvent(ftxui::Event::CtrlZ, 60, 10);
  CHECK(model.EditedText() == "base При");
  model.HandleEditEvent(ftxui::Event::CtrlU, 60, 10);
  CHECK(model.EditedText().empty());
}

TEST_CASE("OrgViewModel syncs nested parent and child checkbox states",
          "[ftxui-org][checkbox]") {
  const std::string doc =
      "- [X] top done\n"          // 0 (cb 0)
      "- [-] parent\n"            // 1 (cb 1)
      "  - [ ] child A\n"         // 2 (cb 2)
      "    + [ ] grandchild\n"    // 3 (cb 3)
      "  - [ ] child B\n"         // 4 (cb 4)
      "- [ ] top open\n";         // 5 (cb 5)
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  OrgViewCallbacks cb;
  auto states = [&]() {
    std::string out;
    for (const auto& c : model.Snapshot().checkboxes) {
      out.push_back(c.state);
    }
    return out;
  };

  // Check grandchild -> child A becomes 'X', parent stays '-', siblings untouched.
  model.SelectVisualRow(3, 60);
  REQUIRE(model.ToggleCheckboxAtCursor(cb));
  CHECK(states() == "X-XX  ");

  // Check child B -> parent becomes 'X'.
  model.SelectVisualRow(4, 60);
  REQUIRE(model.ToggleCheckboxAtCursor(cb));
  CHECK(states() == "XXXXX ");

  // Uncheck grandchild -> child A becomes ' ', parent becomes '-'.
  model.SelectVisualRow(3, 60);
  REQUIRE(model.ToggleCheckboxAtCursor(cb));
  CHECK(states() == "X-  X ");

  // Uncheck child B -> parent becomes ' '.
  model.SelectVisualRow(4, 60);
  REQUIRE(model.ToggleCheckboxAtCursor(cb));
  CHECK(states() == "X     ");

  // Toggle parent directly -> cascades 'X' to all descendants, then ' '.
  model.SelectVisualRow(1, 60);
  REQUIRE(model.ToggleCheckboxAtCursor(cb));
  CHECK(states() == "XXXXX ");
  REQUIRE(model.ToggleCheckboxAtCursor(cb));
  CHECK(states() == "X     ");
}

TEST_CASE("OrgDocument MoveSubtree, PromoteSubtree, and DemoteSubtree preserve tree and headlines",
          "[org][structure]") {
  using namespace orgness::org;
  OrgDocument doc = ParseOrg(
      "* USER A\n"
      ":PROPERTIES:\n"
      ":ID: a\n"
      ":END:\n"
      "body a\n"
      "\n"
      "** TODO [#A] B :dev:\n"
      ":PROPERTIES:\n"
      ":ID: b\n"
      ":END:\n"
      "body b\n"
      "\n"
      "*** ASSISTANT B1\n"
      ":PROPERTIES:\n"
      ":ID: b1\n"
      ":END:\n"
      "body b1\n"
      "\n"
      "** USER C\n"
      ":PROPERTIES:\n"
      ":ID: c\n"
      ":END:\n"
      "body c\n");

  // Boundary guards.
  CHECK_FALSE(MoveSubtree(doc, "a", -1));
  CHECK_FALSE(MoveSubtree(doc, "a", 1));
  CHECK_FALSE(PromoteSubtree(doc, "a"));
  CHECK_FALSE(DemoteSubtree(doc, "a"));
  CHECK_FALSE(DemoteSubtree(doc, "b"));

  // Move sibling B (with child B1) down past C, then back up.
  REQUIRE(MoveSubtree(doc, "b", 1));
  CHECK(doc.Find("a")->children == std::vector<std::string>{"c", "b"});
  {
    const OrgDocument after_move = ParseOrg(doc.raw_source);
    CHECK(after_move.Find("a")->children == std::vector<std::string>{"c", "b"});
  }
  REQUIRE(MoveSubtree(doc, "b", -1));
  CHECK(doc.Find("a")->children == std::vector<std::string>{"b", "c"});

  // Promote middle child B -> root right after A; C stays under A; raw headline preserved.
  REQUIRE(PromoteSubtree(doc, "b"));
  CHECK(doc.root_ids == std::vector<std::string>{"a", "b"});
  CHECK(doc.Find("a")->children == std::vector<std::string>{"c"});
  CHECK(doc.Find("b")->level == 1);
  CHECK(doc.Find("b1")->level == 2);
  CHECK(doc.NodeRawSlice(*doc.Find("b")).starts_with("* TODO [#A] B :dev:\n"));
  const OrgDocument after_promote = ParseOrg(doc.raw_source);
  CHECK(after_promote.root_ids == std::vector<std::string>{"a", "b"});
  CHECK(after_promote.Find("b")->children == std::vector<std::string>{"b1"});
  CHECK(after_promote.Find("a")->children == std::vector<std::string>{"c"});

  // Demote B back under A (even when A was marked collapsed).
  doc.Find("a")->collapsed = true;
  REQUIRE(DemoteSubtree(doc, "b"));
  CHECK_FALSE(doc.Find("a")->collapsed);
  CHECK(doc.root_ids == std::vector<std::string>{"a"});
  CHECK(doc.Find("a")->children == std::vector<std::string>{"c", "b"});
  CHECK(doc.Find("b")->level == 2);
  CHECK(doc.Find("b1")->level == 3);
  {
    const OrgDocument after_demote = ParseOrg(doc.raw_source);
    CHECK(after_demote.Find("a")->children ==
          std::vector<std::string>{"c", "b"});
    CHECK(after_demote.Find("b1")->body == "body b1");
  }

  // Skipped-level child promoted once remains under its parent with level - 1.
  OrgDocument skipped = ParseOrg(
      "* Root\n"
      ":PROPERTIES:\n"
      ":ID: r\n"
      ":END:\n"
      "*** Deep\n"
      ":PROPERTIES:\n"
      ":ID: d\n"
      ":END:\n");
  REQUIRE(PromoteSubtree(skipped, "d"));
  CHECK(skipped.Find("d")->parent_id == "r");
  CHECK(skipped.Find("d")->level == 2);
  CHECK(skipped.Find("r")->children == std::vector<std::string>{"d"});
}

TEST_CASE("OrgViewModel SetIndentBaseLevel removes ancestor offset while keeping level colors",
          "[ftxui-org][narrow]") {
  const std::string doc =
      "*** USER Branch\n"       // 0 (level 3, green) -> 0 guides when base=3
      "branch body\n"           // 1 -> 1 guide (col 0, green)
      "**** ASSISTANT Reply\n"  // 2 (level 4, readonly) -> 1 guide (col 0, green)
      "reply body\n";           // 3 -> 2 guides (col 0 green, col 2 gray)
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  model.SetReadonlyHeadlineLines({2});
  model.SetIndentBaseLevel(3);

  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(5));
  ftxui::Render(screen, model.Render(60, 5, /*focused=*/false));

  CHECK(screen.PixelAt(0, 0).character == "*");
  CHECK(screen.PixelAt(1, 0).character == " ");
  CHECK(screen.PixelAt(2, 0).character == "{");
  CHECK(screen.PixelAt(0, 1).character == "┃");
  CHECK(screen.PixelAt(0, 1).foreground_color == ftxui::Color::GreenLight);
  CHECK(screen.PixelAt(2, 1).character == "b");
  CHECK(screen.PixelAt(0, 3).foreground_color == ftxui::Color::GreenLight);
  CHECK(screen.PixelAt(2, 3).foreground_color ==
        ftxui::Color::RGB(140, 146, 158));
}

TEST_CASE("OrgViewModel MoveToAdjacentBlankLine jumps to visible blank lines or edges",
          "[ftxui-org]") {
  const std::string doc =
      "* First\n"     // 0
      "line 1\n"      // 1
      "\n"            // 2 (blank)
      "* Folded\n"    // 3
      "a\n"           // 4 (hidden)
      "\n"            // 5 (hidden blank)
      "b\n"           // 6 (hidden)
      "   \n"         // 7 (whitespace-only blank)
      "* Last\n"      // 8
      "tail\n";       // 9
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  REQUIRE(model.ToggleFoldAtLine(3));

  CHECK_FALSE(model.MoveToAdjacentBlankLine(-1, 80, 20));
  CHECK(model.MoveToAdjacentBlankLine(1, 80, 20));
  CHECK(model.CursorSourceLine() == 2);
  CHECK(model.MoveToAdjacentBlankLine(1, 80, 20));
  CHECK(model.CursorSourceLine() == 7);
  CHECK(model.MoveToAdjacentBlankLine(1, 80, 20));
  CHECK(model.CursorSourceLine() == 9);
  CHECK_FALSE(model.MoveToAdjacentBlankLine(1, 80, 20));

  CHECK(model.MoveToAdjacentBlankLine(-1, 80, 20));
  CHECK(model.CursorSourceLine() == 7);
  CHECK(model.MoveToAdjacentBlankLine(-1, 80, 20));
  CHECK(model.CursorSourceLine() == 2);
  CHECK(model.MoveToAdjacentBlankLine(-1, 80, 20));
  CHECK(model.CursorSourceLine() == 0);
}

TEST_CASE("SetNodeRawBody turns deeper typed headings into real child nodes",
          "[org][edit]") {
  using namespace orgness::org;
  OrgDocument doc = ParseOrg(
      "* Parent\n"
      ":PROPERTIES:\n"
      ":ID: p\n"
      ":END:\n"
      "** Section\n"
      "intro\n"
      "*** Existing child\n"
      "keep me\n");
  const std::string sec_id = doc.Find("p")->children.front();
  const std::string existing_id = doc.Find(sec_id)->children.front();

  REQUIRE(SetNodeRawBody(
      doc, sec_id,
      "intro\n"
      "#+begin_src md\n"
      "* bullet inside src stays raw\n"
      "#+end_src\n"
      "*** nested 1\n"
      "**** nested 2\n"
      "***** nested 3\n"
      "test_test_test\n"
      "** same level escaped\n"));

  CHECK(doc.raw_source.find("*** nested 1") != std::string::npos);
  CHECK(doc.raw_source.find(",*** nested 1") == std::string::npos);
  CHECK(doc.raw_source.find(",**** nested 2") == std::string::npos);
  CHECK(doc.raw_source.find(",***** nested 3") == std::string::npos);
  CHECK(doc.raw_source.find("\n* bullet inside src stays raw\n") !=
        std::string::npos);
  CHECK(doc.raw_source.find(",** same level escaped") != std::string::npos);

  // New subtree prepended ahead of Existing child without changing existing IDs.
  const auto& kids = doc.Find(sec_id)->children;
  REQUIRE(kids.size() == 2);
  CHECK(kids[1] == existing_id);
  const auto* n1 = doc.Find(kids[0]);
  REQUIRE(n1 != nullptr);
  CHECK(n1->level == 3);
  CHECK(n1->title == "nested 1");
  REQUIRE(n1->children.size() == 1);
  const auto* n2 = doc.Find(n1->children[0]);
  REQUIRE(n2 != nullptr);
  CHECK(n2->level == 4);
  REQUIRE(n2->children.size() == 1);
  const auto* n3 = doc.Find(n2->children[0]);
  REQUIRE(n3 != nullptr);
  CHECK(n3->level == 5);
  CHECK(n3->body.find("test_test_test") != std::string::npos);

  const OrgDocument reparsed = ParseOrg(doc.raw_source);
  CHECK(reparsed.Find("p")->children.size() == 1);
}

TEST_CASE("OrgDocument continuous pure-Raw subtree region and replacement",
          "[org][edit]") {
  using namespace orgness::org;
  OrgDocument doc = ParseOrg(
      "* USER Parent\n"
      ":PROPERTIES:\n"
      ":ID: p\n"
      ":END:\n"
      "intro\n"
      "\n"
      "** Raw One\n"
      ":PROPERTIES:\n"
      ":ID: r1\n"
      ":END:\n"
      "body 1\n"
      "\n"
      "*** Raw Nested\n"
      ":PROPERTIES:\n"
      ":ID: r1a\n"
      ":END:\n"
      "nested body\n"
      "\n"
      "** Raw With Role\n"
      ":PROPERTIES:\n"
      ":ID: r_mix\n"
      ":END:\n"
      "mix intro\n"
      "\n"
      "*** ASSISTANT Reply\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n"
      "answer\n"
      "\n"
      "** Raw Tail\n"
      ":PROPERTIES:\n"
      ":ID: r_tail\n"
      ":END:\n"
      "tail body\n");

  CHECK(IsPureRawSubtree(doc, "r1"));
  CHECK(IsPureRawSubtree(doc, "r1a"));
  CHECK_FALSE(IsPureRawSubtree(doc, "r_mix"));
  CHECK_FALSE(IsPureRawSubtree(doc, "a1"));
  CHECK_FALSE(IsPureRawSubtree(doc, "p"));
  CHECK(SubtreeNodeCount(doc, "p") == 6);
  CHECK(SubtreeNodeCount(doc, "r1") == 2);

  CHECK(EditableRegionRoot(doc, "p") == "p");
  CHECK(EditableRegionRoot(doc, "r1") == "p");
  CHECK(EditableRegionRoot(doc, "r1a") == "p");
  CHECK(EditableRegionRoot(doc, "r1a", "r1") == "r1");
  CHECK(EditableRegionRoot(doc, "r_mix") == "r_mix");
  CHECK(EditableRegionRoot(doc, "r_tail") == "r_tail");
  CHECK(EditableRegionRoot(doc, "a1").empty());

  CHECK(LeadingEditableRawChildCount(doc, "p") == 1);
  CHECK(LeadingEditableRawChildCount(doc, "r1") == 1);
  CHECK(LeadingEditableRawChildCount(doc, "r_mix") == 0);

  const std::string span = GetNodeRawSubtreeBody(doc, "p", 1);
  CHECK(span.find("intro") != std::string::npos);
  CHECK(span.find("** Raw One") != std::string::npos);
  CHECK(span.find("*** Raw Nested") != std::string::npos);
  CHECK(span.find("Raw With Role") == std::string::npos);

  // Re-committing keeps explicit :ID: on r1 and removes deleted r1a cleanly,
  // while leaving r_mix (and a1) and r_tail untouched.
  REQUIRE(SetNodeRawSubtreeBody(
      doc, "p", 1,
      "updated intro\n\n"
      "** Raw One Edited\n"
      ":PROPERTIES:\n"
      ":ID: r1\n"
      ":END:\n"
      "only body 1\n"));
  CHECK(doc.Find("r1") != nullptr);
  CHECK(doc.Find("r1")->title == "Raw One Edited");
  CHECK(doc.Find("r1")->children.empty());
  CHECK(doc.Find("r1a") == nullptr);
  CHECK(doc.Find("p")->children ==
        std::vector<std::string>{"r1", "r_mix", "r_tail"});
  CHECK(doc.Find("a1") != nullptr);

  // Removing all leading Raw subheadings leaves zero orphan nodes.
  REQUIRE(SetNodeRawSubtreeBody(doc, "p", 1, "cleaned\n"));
  CHECK(doc.Find("r1") == nullptr);
  CHECK(doc.Find("p")->children ==
        std::vector<std::string>{"r_mix", "r_tail"});
  CHECK(doc.nodes.size() == 4);
  CHECK(doc.raw_source.find("Raw One") == std::string::npos);
  CHECK(doc.raw_source.find("*** ASSISTANT Reply") != std::string::npos);

  // Empty parent with immediate leading pure-Raw child (single newline gap).
  OrgDocument compact = ParseOrg("* USER Top\n:PROPERTIES:\n:ID: t\n:END:\n** Sub\nhi\n");
  CHECK(LeadingEditableRawChildCount(compact, "t") == 1);
  CHECK(GetNodeRawSubtreeBody(compact, "t", 1) == "** Sub\nhi\n");
  REQUIRE(SetNodeRawSubtreeBody(compact, "t", 1, ""));
  CHECK(compact.Find("t")->children.empty());
  CHECK(compact.nodes.size() == 1);
}

TEST_CASE("OrgDocument DeleteSubtree removes subtree and updates raw source",
          "[org][structure]") {
  using namespace orgness::org;
  OrgDocument doc = ParseOrg(
      "* USER First\n"
      ":PROPERTIES:\n"
      ":ID: f\n"
      ":END:\n"
      "body f\n"
      "\n"
      "** Child 1\n"
      ":PROPERTIES:\n"
      ":ID: c1\n"
      ":END:\n"
      "body c1\n"
      "\n"
      "*** Grandchild\n"
      ":PROPERTIES:\n"
      ":ID: g1\n"
      ":END:\n"
      "body g1\n"
      "\n"
      "* USER Second\n"
      ":PROPERTIES:\n"
      ":ID: s\n"
      ":END:\n"
      "body s\n");

  CHECK_FALSE(DeleteSubtree(doc, "does-not-exist"));
  REQUIRE(DeleteSubtree(doc, "c1"));
  CHECK(doc.Find("c1") == nullptr);
  CHECK(doc.Find("g1") == nullptr);
  CHECK(doc.Find("f")->children.empty());
  CHECK(doc.raw_source.find("Child 1") == std::string::npos);
  CHECK(doc.raw_source.find("Grandchild") == std::string::npos);
  CHECK(doc.raw_source.find("* USER Second") != std::string::npos);

  REQUIRE(DeleteSubtree(doc, "f"));
  CHECK(doc.root_ids == std::vector<std::string>{"s"});
  REQUIRE(DeleteSubtree(doc, "s"));
  CHECK(doc.root_ids.empty());
  CHECK(doc.nodes.empty());
}

TEST_CASE("OrgViewModel supports body-only folding and highlighted headline tint",
          "[ftxui-org][sparse]") {
  const std::string doc =
      "* USER Parent\n"    // 0
      "hidden line 1\n"    // 1
      "hidden line 2\n"    // 2
      "** Child match\n"   // 3
      "child body\n";      // 4

  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  model.SetBodyFoldedLines({0});
  model.SetLineFolded(3, true);
  model.SetHighlightedLines({3});

  CHECK(model.IsLineBodyFolded(0));
  CHECK_FALSE(model.IsLineFolded(0));
  const auto& rows = model.Rows(60);
  REQUIRE(rows.size() == 2);
  CHECK(rows[0].source_line == 0);
  CHECK(rows[0].is_folded);
  CHECK(rows[1].source_line == 3);
  CHECK(rows[1].is_folded);

  // Highlighted row renders with warm amber tint unfocused/non-cursor and blended under cursor.
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(40),
                                      ftxui::Dimension::Fixed(4));
  ftxui::Render(screen, model.Render(40, 4, /*focused=*/true));
  CHECK(screen.PixelAt(4, 1).background_color == ftxui::Color::RGB(44, 39, 24));

  // Jumping to child headline keeps parent body collapsed.
  const uint32_t child_byte = static_cast<uint32_t>(doc.find("** Child"));
  REQUIRE(model.RevealAndJumpToByte(child_byte, 60, 10));
  CHECK(model.IsLineBodyFolded(0));
  ftxui::Render(screen, model.Render(40, 4, /*focused=*/true));
  CHECK(screen.PixelAt(4, 1).background_color == ftxui::Color::RGB(56, 52, 36));

  // Jumping into hidden parent body clears body fold.
  const uint32_t body_byte = static_cast<uint32_t>(doc.find("hidden line 2"));
  REQUIRE(model.RevealAndJumpToByte(body_byte, 60, 10));
  CHECK_FALSE(model.IsLineBodyFolded(0));

  // ToggleFoldAtLine reveals body first, then collapses entire subtree on second press.
  model.SetBodyFoldedLines({0});
  REQUIRE(model.ToggleFoldAtLine(0));
  CHECK_FALSE(model.IsLineBodyFolded(0));
  CHECK_FALSE(model.IsLineFolded(0));
  REQUIRE(model.ToggleFoldAtLine(0));
  CHECK(model.IsLineFolded(0));

  // ReplaceRange shifts both body_folded_lines_ and highlighted_lines_.
  model.SetLineFolded(0, false);
  model.SetBodyFoldedLines({0});
  model.SetHighlightedLines({3});
  model.ReplaceRange(0, 0, "\n");
  CHECK_FALSE(model.IsLineBodyFolded(0));
  CHECK(model.IsLineBodyFolded(1));
  CHECK(model.Rows(60).size() == 3);  // blank line 0, parent line 1, child line 4.
  model.SelectVisualRow(0, 60);
  ftxui::Render(screen, model.Render(40, 4, /*focused=*/true));
  CHECK(screen.PixelAt(4, 2).background_color == ftxui::Color::RGB(44, 39, 24));
}

TEST_CASE("OrgSyntax indexes heading links and footnotes while skipping inline code",
          "[ftxui-org][links][footnote]") {
  const std::string src =
      "* USER Intro\n"
      "Jump to [[*Target Section]] and [[*Target Section][alias]].\n"
      "Ref here[fn:1], Cyrillic[fn:прим-2], inline ignored[fn::anon].\n"
      "Code ignored: ~[fn:1]~ =[[*Nope]]= `https://ignored.example`.\n"
      "\n"
      "[fn:1] Текст сноски с кодом ~[fn:1]~.\n"
      "\n"
      "[fn:прим-2] Вторая сноска.\n";

  OrgSyntax syntax;
  syntax.Parse(src);
  const auto& links = syntax.Snapshot().links;
  REQUIRE(links.size() == 6);

  CHECK(links[0].kind == LinkKind::Heading);
  CHECK(links[0].target == "*Target Section");
  CHECK(links[1].kind == LinkKind::Heading);
  CHECK(links[1].label == "alias");
  CHECK(links[2].kind == LinkKind::FootnoteRef);
  CHECK(links[2].target == "1");
  CHECK(links[3].kind == LinkKind::FootnoteRef);
  CHECK(links[3].target == "прим-2");
  CHECK(links[4].kind == LinkKind::FootnoteDef);
  CHECK(links[4].target == "1");
  CHECK(links[5].kind == LinkKind::FootnoteDef);
  CHECK(links[5].target == "прим-2");
}

TEST_CASE("OrgDocument FindHeadingByLinkTarget normalizes roles, TODO, priority, and case",
          "[org][links]") {
  using namespace orgness::org;
  const OrgDocument doc = ParseOrg(
      "* USER Демо возможностей Org :demo:org:\n"
      ":PROPERTIES:\n:ID: demo\n:END:\n"
      "** TODO [#A] Заголовки   и приоритеты :urgent:\n"
      ":PROPERTIES:\n:ID: todo_h\n:END:\n"
      "** DONE Готово\n"
      ":PROPERTIES:\n:ID: done_h\n:END:\n");

  CHECK(FindHeadingByLinkTarget(doc, "*демо   возможностей org") == "demo");
  CHECK(FindHeadingByLinkTarget(doc, "*USER Демо возможностей Org") == "demo");
  CHECK(FindHeadingByLinkTarget(doc, "*Заголовки и приоритеты") == "todo_h");
  CHECK(FindHeadingByLinkTarget(doc, "*TODO [#A] Заголовки и приоритеты") ==
        "todo_h");
  CHECK(FindHeadingByLinkTarget(doc, "*готово") == "done_h");
  CHECK(FindHeadingByLinkTarget(doc, "*несуществующий").empty());
  CHECK(FindHeadingByLinkTarget(doc, "*").empty());
}

TEST_CASE("OrgViewModel highlights hovered link like active cursor link",
          "[ftxui-org][links][hover]") {
  const std::string src =
      "* USER Top\n"
      "First [[id:a]] and [[id:b]]\n"
      "Second [[*Top]] tail\n";
  OrgViewModel model;
  model.SetSource(src, /*apply_default_folds=*/false);
  const auto active_bg = ftxui::Color::RGB(0, 180, 195);
  const auto active_fg = ftxui::Color::RGB(12, 16, 22);

  // Cursor sits on row 0; hover over [[*Top]] on row 2 (indent_cols = 2, "Second " = 7 -> col 9).
  REQUIRE(model.SetHoveredLinkAtVisualPos(2, 10, 60));
  CHECK_FALSE(model.SetHoveredLinkAtVisualPos(2, 11, 60));  // Same link: no redundant repaint.
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(4));
  ftxui::Render(screen, model.Render(60, 4, /*focused=*/true));
  CHECK(screen.PixelAt(10, 2).background_color == active_bg);
  CHECK(screen.PixelAt(10, 2).foreground_color == active_fg);
  CHECK(screen.PixelAt(10, 2).bold);
  CHECK(screen.PixelAt(10, 2).underlined);

  // Moving onto row 1 ("  First id:a and id:b") selects id:a while hovering id:b highlights both.
  model.SelectVisualRow(1, 60);
  REQUIRE(model.SetHoveredLinkAtVisualPos(1, 18, 60));
  ftxui::Render(screen, model.Render(60, 4, /*focused=*/true));
  CHECK(screen.PixelAt(9, 1).background_color == active_bg);
  CHECK(screen.PixelAt(18, 1).background_color == active_bg);

  // Moving off any link clears hover cleanly.
  REQUIRE(model.SetHoveredLinkAtVisualPos(2, 3, 60));
  CHECK_FALSE(model.SetHoveredLinkAtVisualPos(2, 4, 60));
  ftxui::Render(screen, model.Render(60, 4, /*focused=*/true));
  CHECK(screen.PixelAt(18, 1).background_color != active_bg);

  // Links inside active inline edit span do not show hover pill.
  const uint32_t s = static_cast<uint32_t>(src.find("First"));
  const uint32_t e = static_cast<uint32_t>(src.find("tail")) + 4;
  REQUIRE(model.BeginInlineEdit(s, e, s, 60, 10));
  CHECK_FALSE(model.SetHoveredLinkAtVisualPos(1, 22, 60));
}

TEST_CASE("OrgSyntax splits CodeBlockSpan language from Babel header arguments",
          "[ftxui-org][babel]") {
  const std::string src =
      "* USER Code\n"
      "#+begin_src Python :file plot.png :timeout 10\n"
      "print(1)\n"
      "#+end_src\n";
  OrgSyntax syntax;
  syntax.Parse(src);
  REQUIRE(syntax.Snapshot().blocks.size() == 1);
  CHECK(syntax.Snapshot().blocks[0].block_type == "src");
  CHECK(syntax.Snapshot().blocks[0].language == "python");
  CHECK(syntax.Snapshot().blocks[0].header_args == ":file plot.png :timeout 10");
}

TEST_CASE("DocHistory manages branching undo/redo tree and capacity caps",
          "[org][history]") {
  using namespace orgness::org;
  auto view = [](std::string cid, int scroll) {
    ViewCursorState v;
    v.cursor_node_id = std::move(cid);
    v.scroll_y = scroll;
    return v;
  };

  DocHistory h(/*max_nodes=*/4, /*max_bytes=*/4096);
  h.Reset("* v1\n", view("n1", 1), /*saved_to_disk=*/false);
  CHECK_FALSE(h.CanUndo());
  CHECK_FALSE(h.CanRedo());
  CHECK_FALSE(h.Undo(view("n1", 1)).has_value());

  h.CommitEdit("* v1\n", view("n1", 1), "* v2\n", view("n2", 2),
               EditKind::InlineEdit, "v2");
  h.CommitEdit("* v2\n", view("n2", 2), "* v3\n", view("n3", 3),
               EditKind::InlineEdit, "v3");
  CHECK(h.UndoCount() == 2);

  auto u1 = h.Undo(view("n3", 3));
  REQUIRE(u1.has_value());
  CHECK(u1->raw_source == "* v2\n");
  REQUIRE(u1->view_state.has_value());
  CHECK(u1->view_state->cursor_node_id == "n2");
  CHECK(u1->view_state->scroll_y == 2);
  CHECK(h.RedoCount() == 1);

  auto u2 = h.Undo(view("n2", 2));
  REQUIRE(u2.has_value());
  CHECK(u2->raw_source == "* v1\n");

  auto r1 = h.Redo(view("n1", 1));
  REQUIRE(r1.has_value());
  CHECK(r1->raw_source == "* v2\n");

  // Editing after undo creates a sibling branch instead of losing v3.
  h.CommitEdit("* v2\n", view("n2", 2), "* v2b\n", view("n2b", 4),
               EditKind::InlineEdit, "v2b");
  CHECK(h.BranchCount() == 2);
  CHECK_FALSE(h.CanRedo());

  // Stepping back to v2 exposes both branches (v3 and v2b).
  auto fork = h.Undo(view("n2b", 4));
  REQUIRE(fork.has_value());
  CHECK(fork->child_count == 2);

  // Exceeding max_nodes prunes oldest unprotected leaf/root while keeping active path.
  h.CommitEdit("* v2\n", view("n2", 2), "* v4\n", view("n4", 5),
               EditKind::InlineEdit, "v4");
  h.CommitEdit("* v4\n", view("n4", 5), "* v5\n", view("n5", 6),
               EditKind::InlineEdit, "v5");
  CHECK(h.NodeCount() <= 4);
  CHECK(h.CurrentSource() == "* v5\n");
  CHECK(h.Undo()->raw_source == "* v4\n");
}

TEST_CASE("OrgSyntax highlights underline, comments, hr, blocks, terms, TODO, priorities, dates, cookies, and formulas",
          "[ftxui-org][syntax]") {
  const std::string doc =
      "#+TODO: TODO WIP | DONE\n"
      "* TODO [#A] Задача [1/3]\n"
      "SCHEDULED: <2026-12-10 Thu 10:00> DEADLINE: <2026-12-12 Sat>\n"
      "** WIP [#B] В процессе [33%]\n"
      "** DONE [#C] Готово\n"
      "** ASSISTANT THINKING\n"
      "** STREAMING Загрузка\n"
      "** USER Системная роль\n"
      "# Обычный комментарий\n"
      "Текст _подчёркнутый_ и foo_bar_baz, дата [2026-12-09 Wed 11:25].\n"
      "Формула $E = mc^2$, цена $5 and $10 или $5,$10, код ~$x$~.\n"
      "$$\\int_0^1 x\\,dx$$\n"
      "-----\n"
      "- Tree-sitter :: инкрементальный парсер\n"
      "#+begin_quote\n"
      "Цитата *жирная*\n"
      "#+end_quote\n"
      "#+begin_verse\n"
      "Строка стиха\n"
      "#+end_verse\n"
      "#+begin_center\n"
      "По центру\n"
      "#+end_center\n";

  OrgSyntax syntax;
  const OrgSnapshot& snap = syntax.Parse(doc);

  auto has_hl_at = [&](size_t pos, size_t len, HighlightKind kind) {
    if (pos == std::string::npos) return false;
    const uint32_t s = static_cast<uint32_t>(pos);
    const uint32_t e = s + static_cast<uint32_t>(len);
    for (const auto& h : snap.highlights) {
      if (h.kind == kind && h.start_byte <= s && h.end_byte >= e) {
        return true;
      }
    }
    return false;
  };
  auto has_hl = [&](std::string_view needle, HighlightKind kind) {
    return has_hl_at(doc.find(needle), needle.size(), kind);
  };

  CHECK(has_hl_at(doc.find("* TODO") + 2, 4, HighlightKind::TodoKeyword));
  CHECK(has_hl_at(doc.find("** WIP") + 3, 3, HighlightKind::TodoKeyword));
  CHECK(has_hl_at(doc.find("** DONE") + 3, 4, HighlightKind::DoneKeyword));
  CHECK(has_hl_at(doc.find("ASSISTANT"), 9, HighlightKind::RoleAssistant));
  CHECK(has_hl_at(doc.find("THINKING"), 8, HighlightKind::StatusThinking));
  CHECK(has_hl_at(doc.find("STREAMING"), 9, HighlightKind::StatusStreaming));
  CHECK(has_hl_at(doc.find("USER"), 4, HighlightKind::RoleUser));
  CHECK_FALSE(has_hl("USER", HighlightKind::TodoKeyword));
  CHECK(has_hl("[#A]", HighlightKind::PriorityA));
  CHECK(has_hl("[#B]", HighlightKind::PriorityB));
  CHECK(has_hl("[#C]", HighlightKind::PriorityC));
  CHECK(has_hl("[1/3]", HighlightKind::Cookie));
  CHECK(has_hl("[33%]", HighlightKind::Cookie));
  CHECK(has_hl("SCHEDULED:", HighlightKind::PlanningKeyword));
  CHECK(has_hl("DEADLINE:", HighlightKind::PlanningKeyword));
  CHECK(has_hl("<2026-12-10 Thu 10:00>", HighlightKind::TimestampActive));
  CHECK(has_hl("<2026-12-12 Sat>", HighlightKind::TimestampActive));
  CHECK(has_hl("[2026-12-09 Wed 11:25]", HighlightKind::TimestampInactive));
  CHECK(has_hl("# Обычный комментарий", HighlightKind::Comment));
  CHECK_FALSE(has_hl("# Обычный комментарий", HighlightKind::Directive));
  CHECK(has_hl("_подчёркнутый_", HighlightKind::Underline));
  CHECK_FALSE(has_hl("_bar_", HighlightKind::Underline));
  CHECK(has_hl("Tree-sitter", HighlightKind::DescTerm));
  CHECK(has_hl("Цитата", HighlightKind::QuoteBody));
  CHECK(has_hl("*жирная*", HighlightKind::Bold));
  CHECK(has_hl("Строка стиха", HighlightKind::QuoteBody));
  CHECK(has_hl("По центру", HighlightKind::CenterBody));
  CHECK(has_hl("$E = mc^2$", HighlightKind::Formula));
  CHECK(has_hl("$$\\int_0^1 x\\,dx$$", HighlightKind::Formula));
  CHECK(snap.hr_lines.size() == 1);
  REQUIRE(snap.formulas.size() == 2);
  CHECK_FALSE(snap.formulas[0].display);
  CHECK(snap.formulas[0].tex == "E = mc^2");
  CHECK(snap.formulas[1].display);
  CHECK(snap.formulas[1].tex == "\\int_0^1 x\\,dx");
  CHECK(snap.links.empty());
}

TEST_CASE("OrgViewModel conceals descriptive links off cursor row and preserves click hit-testing",
          "[ftxui-org][links]") {
  const std::string doc =
      "Top line\n"
      "См. [[id:n-06][финальная]] и [[*Top]] и [fn:1]\n"
      "https://example.com\n";
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);

  auto row_text = [](const ftxui::Screen& scr, int y, int w) {
    std::string out;
    for (int x = 0; x < w; ++x) {
      out += scr.PixelAt(x, y).character;
    }
    while (!out.empty() && out.back() == ' ') {
      out.pop_back();
    }
    return out;
  };

  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(4));
  ftxui::Render(screen, model.Render(60, 4, /*focused=*/true));
  CHECK(row_text(screen, 1, 60) == "См. финальная и *Top и [fn:1]");
  CHECK(row_text(screen, 2, 60) == "https://example.com");

  // Hit-testing on concealed row 1 lands on "финальная" (cols 4..12), not past it.
  const auto hit = model.LinkAtVisualPos(1, 5, 60);
  REQUIRE(hit.has_value());
  CHECK(hit->target == "id:n-06");
  CHECK_FALSE(model.LinkAtVisualPos(1, 14, 60).has_value());
  const auto hit2 = model.LinkAtVisualPos(1, 17, 60);
  REQUIRE(hit2.has_value());
  CHECK(hit2->target == "*Top");

  // Moving cursor onto row 1 in view mode keeps links concealed.
  model.MoveCursor(1, 60, 4);
  auto screen2 = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                       ftxui::Dimension::Fixed(4));
  ftxui::Render(screen2, model.Render(60, 4, /*focused=*/true));
  CHECK(row_text(screen2, 1, 60) == "См. финальная и *Top и [fn:1]");

  // Entering inline edit reveals raw link brackets and target.
  const uint32_t l1_start = model.Snapshot().line_starts[1];
  const uint32_t l1_end = model.Snapshot().line_ends[1];
  REQUIRE(model.BeginInlineEdit(l1_start, l1_end, l1_start, 60, 4));
  auto screen_edit = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                           ftxui::Dimension::Fixed(4));
  ftxui::Render(screen_edit, model.Render(60, 4, /*focused=*/true));
  CHECK(row_text(screen_edit, 1, 60) ==
        "См. [[id:n-06][финальная]] и [[*Top]] и [fn:1]");
  model.EndInlineEdit();

  // Clicking on the concealed link while cursor sits on row 0 follows id:n-06.
  model.MoveCursor(-1, 60, 4);
  std::string followed;
  OrgViewCallbacks cbs;
  cbs.on_follow_link = [&](const LinkSpan& l) { followed = l.target; };
  auto comp = MakeOrgView({
      .model = &model,
      .callbacks = cbs,
      .width = [] { return 60; },
      .height = [] { return 4; },
      .focused = [] { return true; },
  });
  auto screen3 = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                       ftxui::Dimension::Fixed(4));
  ftxui::Render(screen3, comp->Render());
  ftxui::Mouse m;
  m.button = ftxui::Mouse::Left;
  m.motion = ftxui::Mouse::Pressed;
  m.x = 6;
  m.y = 1;
  CHECK(comp->OnEvent(ftxui::Event::Mouse("", m)));
  // Link follow waits for non-drag release so dragging across a link selects
  // text without launching the link target.
  CHECK(followed.empty());
  m.motion = ftxui::Mouse::Released;
  CHECK(comp->OnEvent(ftxui::Event::Mouse("", m)));
  CHECK(followed == "id:n-06");
}

TEST_CASE("OrgViewModel renders aligned Unicode Org tables with Cyrillic widths, decorators, and wide wrap",
          "[ftxui-org][table]") {
  const std::string doc =
      "Header\n"
      "| Товар | Ссылка |\n"
      "|---+---|\n"
      "| Яблоки | [[id:n-05][узлу]] |\n"
      "| Кофе в зёрнах | ок |\n"
      "-----\n"
      "#+begin_quote\n"
      "Цитата\n"
      "#+end_quote\n"
      "#+begin_center\n"
      "Центр\n"
      "#+end_center\n";
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(50),
                                      ftxui::Dimension::Fixed(14));
  ftxui::Render(screen, model.Render(50, 14, /*focused=*/true));

  auto bar_cols = [&](int y) {
    std::vector<int> cols;
    for (int x = 0; x < 50; ++x) {
      const std::string& ch = screen.PixelAt(x, y).character;
      if (ch == "│" || ch == "├" || ch == "┼" || ch == "┤") {
        cols.push_back(x);
      }
    }
    return cols;
  };
  const auto c_hdr = bar_cols(1);
  REQUIRE(c_hdr.size() == 3);
  CHECK(c_hdr == bar_cols(2));
  CHECK(c_hdr == bar_cols(3));
  CHECK(c_hdr == bar_cols(4));
  CHECK(screen.PixelAt(c_hdr[1], 2).character == "┼");
  CHECK(screen.PixelAt(c_hdr[0] + 1, 2).character == "─");

  // Concealed link "узлу" starts 2 cells after middle border "│ ".
  const auto hit = model.LinkAtVisualPos(3, c_hdr[1] + 2, 50);
  REQUIRE(hit.has_value());
  CHECK(hit->target == "id:n-05");
  CHECK_FALSE(model.LinkAtVisualPos(3, c_hdr[1] + 7, 50).has_value());

  // HR line, quote left bar, and centered line padding.
  CHECK(screen.PixelAt(0, 5).character == "─");
  CHECK(screen.PixelAt(49, 5).character == "─");
  CHECK(screen.PixelAt(0, 7).character == "▎");
  CHECK(screen.PixelAt(0, 10).character == " ");
  CHECK(screen.PixelAt((50 - 5) / 2, 10).character == "Ц");

  // Wide table falls back to wrapping instead of clipping trailing column.
  OrgViewModel wide;
  wide.SetSource(
      "top\n"
      "| Очень длинная первая колонка | Очень длинная вторая колонка | ФИНАЛ |\n",
      /*apply_default_folds=*/false);
  CHECK(wide.TotalVisualRows(32) > 2);
}

TEST_CASE("OrgViewModel auto-updates checkbox progress cookies in descending byte order",
          "[ftxui-org][checkbox][cookie]") {
  const std::string doc =
      "* Tasks [1/3] [33%] ~[0/9]~\n"   // 0
      "- [X] done\n"                     // 1
      "- [-] group [/] [%]\n"            // 2
      "  - [X] child A\n"                // 3
      "  - [ ] child B\n"                // 4
      "- [ ] open\n";                    // 5
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);

  std::vector<uint32_t> starts;
  OrgViewCallbacks cbs;
  cbs.on_replace_text = [&](uint32_t s, uint32_t e, std::string_view rep) {
    starts.push_back(s);
    model.ReplaceRange(s, e, rep);
  };

  model.SelectVisualRow(4, 60);
  REQUIRE(model.ToggleCheckboxAtCursor(cbs));
  REQUIRE(starts.size() >= 4);
  CHECK(std::is_sorted(starts.begin(), starts.end(), std::greater<uint32_t>{}));
  CHECK(model.Snapshot().LineText(0) == "* Tasks [2/3] [66%] ~[0/9]~");
  CHECK(model.Snapshot().LineText(2) == "- [X] group [2/2] [100%]");

  // Uncheck child A -> group drops back to [-] [1/2] [50%], headline to [1/3] [33%].
  model.SelectVisualRow(3, 60);
  REQUIRE(model.ToggleCheckboxAtCursor(cbs));
  CHECK(model.Snapshot().LineText(0) == "* Tasks [1/3] [33%] ~[0/9]~");
  CHECK(model.Snapshot().LineText(2) == "- [-] group [1/2] [50%]");

  // Uncheck child B -> group becomes [ ] [0/2] [0%].
  model.SelectVisualRow(4, 60);
  REQUIRE(model.ToggleCheckboxAtCursor(cbs));
  CHECK(model.Snapshot().LineText(2) == "- [ ] group [0/2] [0%]");
}

TEST_CASE("RenderLatexInline and RenderLatexBlock convert LaTeX math to Unicode",
          "[ftxui-org][latex]") {
  CHECK(RenderLatexInline("E = mc^2") == "E = mc²");
  CHECK(RenderLatexInline("x_i + y_{12} \\le \\alpha \\to \\mathbb{R}") ==
        "xᵢ + y₁₂ ≤ α → ℝ");
  CHECK(RenderLatexInline("\\frac{a + b}{2}") == "(a + b)/2");
  CHECK(RenderLatexInline("\\frac{\\sqrt{\\pi}}{2}") == "√π/2");
  CHECK(RenderLatexInline("\\sum_{i=1}^{n} i = \\frac{n(n+1)}{2}") ==
        "∑ᵢ₌₁ⁿ i = n(n + 1)/2");
  CHECK(RenderLatexInline("\\sqrt[3]{x}") == "∛x");

  const auto gauss = RenderLatexBlock(
      "\\int_0^\\infty e^{-x^2}\\,dx = \\frac{\\sqrt{\\pi}}{2}");
  REQUIRE(gauss.size() == 3);
  CHECK(gauss[0].find("∞") != std::string::npos);
  CHECK(gauss[0].find("√π") != std::string::npos);
  CHECK(gauss[1] == "∫ e⁻ˣ² dx = ──");
  CHECK(gauss[2].find("0") != std::string::npos);
  CHECK(gauss[2].find("2") != std::string::npos);

  const auto mat = RenderLatexBlock("\\begin{pmatrix} a & b \\\\ c & d \\end{pmatrix}");
  REQUIRE(mat.size() == 2);
  CHECK(mat[0].find("⎛") != std::string::npos);
  CHECK(mat[1].find("⎝") != std::string::npos);

  // Unbalanced deeply nested braces terminate safely without recursing forever.
  CHECK_FALSE(RenderLatexInline(std::string(64, '{') + "x").empty());
}

TEST_CASE("OrgViewModel renders Unicode formulas in view mode and raw LaTeX while editing",
          "[ftxui-org][latex]") {
  const std::string doc =
      "See $E = mc^2$ and [[id:n-1][ref]]\n"
      "$$\\int_0^\\infty e^{-x^2}\\,dx = \\frac{\\sqrt{\\pi}}{2}$$\n"
      "| Формула | $x^2$ |\n"
      "| Долгое имя | ok |\n";
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);

  // No synthetic Kitty media link is produced for formulas anymore.
  MediaHooks hooks;
  hooks.is_media_link = [](const LinkSpan&) { return true; };
  model.SetMediaHooks(hooks);
  CHECK_FALSE(model.MediaLinkAtLine(0).has_value());
  CHECK_FALSE(model.MediaLinkAtLine(1).has_value());

  auto row_text = [](const ftxui::Screen& scr, int y, int w) {
    std::string out;
    for (int x = 0; x < w; ++x) {
      out += scr.PixelAt(x, y).character;
    }
    while (!out.empty() && out.back() == ' ') {
      out.pop_back();
    }
    return out;
  };

  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(8));
  ftxui::Render(screen, model.Render(60, 8, /*focused=*/true));
  CHECK(row_text(screen, 0, 60) == "See E = mc² and ref");
  CHECK(row_text(screen, 2, 60) == "  ∫ e⁻ˣ² dx = ──");

  // Link hit-test on row 0 accounts for shortened Unicode formula width ("See E = mc² and " = 16).
  const auto hit = model.LinkAtVisualPos(0, 16, 60);
  REQUIRE(hit.has_value());
  CHECK(hit->target == "id:n-1");
  CHECK_FALSE(model.LinkAtVisualPos(0, 5, 60).has_value());

  // Inline formula inside aligned Unicode table cell keeps right border aligned.
  CHECK(row_text(screen, 4, 60) == "│ Формула    │ x² │");
  CHECK(row_text(screen, 5, 60) == "│ Долгое имя │ ok │");

  // Entering inline edit exposes raw LaTeX delimiters and collapses 2D layout.
  const uint32_t s = 0;
  const uint32_t e = model.Snapshot().line_ends[1];
  REQUIRE(model.BeginInlineEdit(s, e, s, 60, 8));
  auto edit_screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(80),
                                           ftxui::Dimension::Fixed(6));
  ftxui::Render(edit_screen, model.Render(80, 6, /*focused=*/true));
  CHECK(row_text(edit_screen, 0, 80) == "See $E = mc^2$ and [[id:n-1][ref]]");
  CHECK(row_text(edit_screen, 1, 80) ==
        "$$\\int_0^\\infty e^{-x^2}\\,dx = \\frac{\\sqrt{\\pi}}{2}$$");
}

TEST_CASE("OrgViewModel renders headline roles in braces and statuses in brackets with distinct colors",
          "[ftxui-org][headline]") {
  const std::string doc =
      "* USER TODO Prompt [[id:n-1][ref]]\n"
      "* ASSISTANT THINKING\n"
      "* ASSISTANT STREAMING Reply\n"
      "* SYSTEM Context\n"
      "* MERGE Combined\n"
      "* DONE Finished\n";
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);

  auto row_text = [](const ftxui::Screen& scr, int y, int w) {
    std::string out;
    for (int x = 0; x < w; ++x) {
      out += scr.PixelAt(x, y).character;
    }
    while (!out.empty() && out.back() == ' ') {
      out.pop_back();
    }
    return out;
  };

  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(6));
  ftxui::Render(screen, model.Render(60, 6, /*focused=*/true));
  CHECK(row_text(screen, 0, 60) == "* {USER} [TODO] Prompt ref");
  CHECK(row_text(screen, 1, 60) == "* {ASSISTANT} [THINKING]");
  CHECK(row_text(screen, 2, 60) == "* {ASSISTANT} [STREAMING] Reply");
  CHECK(row_text(screen, 3, 60) == "* {SYSTEM} Context");
  CHECK(row_text(screen, 4, 60) == "* {MERGE} Combined");
  CHECK(row_text(screen, 5, 60) == "* [DONE] Finished");

  // Distinct foreground colors across roles and statuses.
  const auto c_user = screen.PixelAt(2, 0).foreground_color;
  const auto c_todo = screen.PixelAt(9, 0).foreground_color;
  const auto c_assistant = screen.PixelAt(2, 1).foreground_color;
  const auto c_thinking = screen.PixelAt(14, 1).foreground_color;
  const auto c_streaming = screen.PixelAt(14, 2).foreground_color;
  const auto c_system = screen.PixelAt(2, 3).foreground_color;
  const auto c_merge = screen.PixelAt(2, 4).foreground_color;
  const auto c_done = screen.PixelAt(2, 5).foreground_color;
  CHECK(c_user != c_assistant);
  CHECK(c_user != c_system);
  CHECK(c_user != c_merge);
  CHECK(c_assistant != c_system);
  CHECK(c_assistant != c_merge);
  CHECK(c_todo != c_done);
  CHECK(c_thinking != c_streaming);
  CHECK(c_thinking != c_todo);
  CHECK(c_streaming != c_assistant);

  // Link hit-test accounts for the added "{}" and "[]" badge widths ("* {USER} [TODO] Prompt " = 23).
  const auto hit = model.LinkAtVisualPos(0, 23, 60);
  REQUIRE(hit.has_value());
  CHECK(hit->target == "id:n-1");

  // Inline edit reveals raw org headline text without injected braces/brackets.
  REQUIRE(model.BeginInlineEdit(0, model.Snapshot().line_ends[0], 0, 60, 6));
  auto edit_screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                           ftxui::Dimension::Fixed(2));
  ftxui::Render(edit_screen, model.Render(60, 2, /*focused=*/true));
  CHECK(row_text(edit_screen, 0, 60) == "* USER TODO Prompt [[id:n-1][ref]]");
  CHECK(model.Snapshot().source == doc);
}

TEST_CASE("OrgViewModel ignores pipes inside table inline code and marks THREAD: new headlines",
          "[ftxui-org][table][headline]") {
  const std::string doc =
      "| Таблица | ~| a | b |~ | ok |\n"
      "| Имя     | x ~ y       | да |\n"
      "* USER Branch B [[id:n-2][link]]\n"
      ":PROPERTIES:\n"
      ":THREAD: new\n"
      ":END:\n"
      "body\n";
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/true);

  auto row_text = [](const ftxui::Screen& scr, int y, int w) {
    std::string out;
    for (int x = 0; x < w; ++x) {
      out += scr.PixelAt(x, y).character;
    }
    while (!out.empty() && out.back() == ' ') {
      out.pop_back();
    }
    return out;
  };

  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(6));
  ftxui::Render(screen, model.Render(60, 6, /*focused=*/true));
  CHECK(row_text(screen, 0, 60) == "│ Таблица │ ~| a | b |~ │ ok │");
  CHECK(row_text(screen, 1, 60) == "│ Имя     │ x ~ y       │ да │");
  CHECK(row_text(screen, 2, 60) == "* {USER} Branch B link");

  // Hit-test accounts for "{}" (+2): "* {USER} Branch B " = 18 cols.
  const auto hit = model.LinkAtVisualPos(2, 18, 60);
  REQUIRE(hit.has_value());
  CHECK(hit->target == "id:n-2");

  // Removing :THREAD: new clears the marker on incremental reparse.
  const size_t pos = doc.find(":THREAD: new\n");
  REQUIRE(pos != std::string::npos);
  model.ReplaceRange(static_cast<uint32_t>(pos),
                     static_cast<uint32_t>(pos + 13), "");
  auto updated = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                       ftxui::Dimension::Fixed(6));
  ftxui::Render(updated, model.Render(60, 6, /*focused=*/true));
  CHECK(row_text(updated, 2, 60) == "* {USER} Branch B link");
}

TEST_CASE("OrgViewModel collapses leading headline stars when org_indent is on",
          "[ftxui-org]") {
  const std::string doc =
      "* Root\n"
      "*** USER Deep [[id:n-9][go]]\n"
      ":PROPERTIES:\n"
      ":THREAD: new\n"
      ":END:\n"
      "body\n";
  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/true);

  auto row_text = [](const ftxui::Screen& scr, int y, int w) {
    std::string out;
    for (int x = 0; x < w; ++x) {
      out += scr.PixelAt(x, y).character;
    }
    while (!out.empty() && out.back() == ' ') {
      out.pop_back();
    }
    return out;
  };

  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(4));
  ftxui::Render(screen, model.Render(60, 4, /*focused=*/true));
  CHECK(row_text(screen, 0, 60) == "* Root");
  // Level 2 is skipped between * Root and *** USER, so *** compacts directly
  // under level 1 with no blank gap column.
  CHECK(row_text(screen, 1, 60) == "┃ * {USER} Deep go");

  // "┃ " (2 cols) + "* {USER} Deep " (14 cols) = col 16 hits [[id:n-9][go]].
  const auto hit = model.LinkAtVisualPos(1, 16, 60);
  REQUIRE(hit.has_value());
  CHECK(hit->target == "id:n-9");

  // Raw stars reappear while editing the heading line.
  const uint32_t s = static_cast<uint32_t>(doc.find("*** USER"));
  const uint32_t e = static_cast<uint32_t>(doc.find('\n', s));
  REQUIRE(model.BeginInlineEdit(s, e, s, 60, 4));
  auto editing = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                       ftxui::Dimension::Fixed(4));
  ftxui::Render(editing, model.Render(60, 4, /*focused=*/true));
  CHECK(row_text(editing, 1, 60).find("*** USER Deep") != std::string::npos);
}

TEST_CASE("OrgViewModel renders SCHEDULED inline right after headline role",
          "[ftxui-org]") {
  auto row_text = [](const ftxui::Screen& scr, int y, int w) {
    std::string out;
    for (int x = 0; x < w; ++x) {
      out += scr.PixelAt(x, y).character;
    }
    while (!out.empty() && out.back() == ' ') {
      out.pop_back();
    }
    return out;
  };
  auto render_rows = [&](OrgViewModel& model, int w, int h) {
    auto scr = ftxui::Screen::Create(ftxui::Dimension::Fixed(w),
                                     ftxui::Dimension::Fixed(h));
    ftxui::Render(scr, model.Render(w, h, /*focused=*/true));
    std::vector<std::string> out;
    for (int y = 0; y < h; ++y) {
      out.push_back(row_text(scr, y, w));
    }
    return out;
  };

  const std::string doc =
      "** USER Ping [[id:n-1][go]]\n"
      "SCHEDULED: <2026-12-11 Fri 10:30>\n"
      "body one\n"
      "** USER Done item\n"
      "CLOSED: [2026-12-11 Fri 09:22] SCHEDULED: [2026-12-11 Fri 09:22]\n"
      "** USER With deadline\n"
      "SCHEDULED: <2026-12-11 Fri 11:00> DEADLINE: <2026-12-12 Sat>\n"
      "* TODO Plain task\n"
      "SCHEDULED: <2026-12-11 Fri 12:00>\n"
      "** USER After props\n"
      ":PROPERTIES:\n"
      ":ID: n-5\n"
      ":END:\n"
      "SCHEDULED: <2026-12-11 Fri 13:00 +1d>\n";

  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/true);
  const auto rows = render_rows(model, 90, 12);
  // Top-level "**" headings have no level-1 ancestor, so they start flush left
  // until "* TODO Plain task" opens level 1.
  CHECK(rows[0] == "* {USER} SCHEDULED: <2026-12-11 Fri 10:30> Ping go");
  CHECK(rows[1] == "┃ body one");
  CHECK(rows[2] == "* {USER} SCHEDULED: [2026-12-11 Fri 09:22] Done item");
  CHECK(rows[3] == "┃ CLOSED: [2026-12-11 Fri 09:22]");
  CHECK(rows[4] == "* {USER} SCHEDULED: <2026-12-11 Fri 11:00> With deadline");
  CHECK(rows[5] == "┃ DEADLINE: <2026-12-12 Sat>");
  CHECK(rows[6] == "* SCHEDULED: <2026-12-11 Fri 12:00> [TODO] Plain task");
  CHECK(rows[7] == "┃ * {USER} SCHEDULED: <2026-12-11 Fri 13:00 +1d> After props");
  CHECK(rows[8] == "┃ ┃ :PROPERTIES:...");
  CHECK(rows[9].empty());

  // Link hit-test accounts for the inlined SCHEDULED span.
  // "* {USER} SCHEDULED: <2026-12-11 Fri 10:30> Ping " = 48 cols.
  const auto hit = model.LinkAtVisualPos(0, 48, 90);
  REQUIRE(hit.has_value());
  CHECK(hit->target == "id:n-1");

  // Editing the heading reveals raw multi-line headline + planning line.
  const uint32_t s = 0;
  const uint32_t e = static_cast<uint32_t>(doc.find("body one") - 1);
  REQUIRE(model.BeginInlineEdit(s, e, s, 90, 12));
  const auto edit_rows = render_rows(model, 90, 12);
  CHECK(edit_rows[0] == "** USER Ping [[id:n-1][go]]");
  CHECK(edit_rows[1] == "┃ SCHEDULED: <2026-12-11 Fri 10:30>");
  model.EndInlineEdit();

  // Also works when org_indent is disabled.
  OrgViewOptions no_indent;
  no_indent.org_indent = false;
  OrgViewModel flat(no_indent);
  flat.SetSource("* USER Flat\nSCHEDULED: <2026-12-11 Fri 14:00>\n", true);
  const auto flat_rows = render_rows(flat, 80, 4);
  CHECK(flat_rows[0] == "* {USER} SCHEDULED: <2026-12-11 Fri 14:00> Flat");
  CHECK(flat_rows[1].empty());

  OrgViewModel sum;
  sum.SetSource("** SUMMARY Context summary\n:PROPERTIES:\n:ID: s1\n:END:\n- Goal :: ship\n", true);
  const auto sum_rows = render_rows(sum, 60, 3);
  CHECK(sum_rows[0] == "* {SUMMARY} Context summary");
}

TEST_CASE("OrgSyntax incremental ReplaceRange matches fresh Parse byte-for-byte",
          "[ftxui-org][syntax][incremental]") {
  auto expect_identical = [](const OrgSnapshot& inc, const OrgSnapshot& ref,
                             const std::string& label) {
    INFO("Edit step: " << label);
    REQUIRE(inc.source == ref.source);
    REQUIRE(inc.line_starts == ref.line_starts);
    REQUIRE(inc.line_ends == ref.line_ends);
    REQUIRE(inc.headline_lines == ref.headline_lines);
    REQUIRE(inc.new_thread_lines == ref.new_thread_lines);
    REQUIRE(inc.hr_lines == ref.hr_lines);

    REQUIRE(inc.folds.size() == ref.folds.size());
    for (size_t i = 0; i < ref.folds.size(); ++i) {
      INFO("fold[" << i << "]");
      CHECK(inc.folds[i].kind == ref.folds[i].kind);
      CHECK(inc.folds[i].start_line == ref.folds[i].start_line);
      CHECK(inc.folds[i].end_line == ref.folds[i].end_line);
      CHECK(inc.folds[i].level == ref.folds[i].level);
      CHECK(inc.folds[i].name == ref.folds[i].name);
    }

    REQUIRE(inc.links.size() == ref.links.size());
    for (size_t i = 0; i < ref.links.size(); ++i) {
      INFO("link[" << i << "]");
      CHECK(inc.links[i].line == ref.links[i].line);
      CHECK(inc.links[i].start_byte == ref.links[i].start_byte);
      CHECK(inc.links[i].end_byte == ref.links[i].end_byte);
      CHECK(inc.links[i].kind == ref.links[i].kind);
      CHECK(inc.links[i].target == ref.links[i].target);
      CHECK(inc.links[i].label == ref.links[i].label);
      CHECK(inc.links[i].attr_width_px == ref.links[i].attr_width_px);
    }

    REQUIRE(inc.formulas.size() == ref.formulas.size());
    for (size_t i = 0; i < ref.formulas.size(); ++i) {
      INFO("formula[" << i << "]");
      CHECK(inc.formulas[i].line == ref.formulas[i].line);
      CHECK(inc.formulas[i].end_line == ref.formulas[i].end_line);
      CHECK(inc.formulas[i].start_byte == ref.formulas[i].start_byte);
      CHECK(inc.formulas[i].end_byte == ref.formulas[i].end_byte);
      CHECK(inc.formulas[i].display == ref.formulas[i].display);
      CHECK(inc.formulas[i].tex == ref.formulas[i].tex);
    }

    REQUIRE(inc.checkboxes.size() == ref.checkboxes.size());
    for (size_t i = 0; i < ref.checkboxes.size(); ++i) {
      INFO("checkbox[" << i << "]");
      CHECK(inc.checkboxes[i].line == ref.checkboxes[i].line);
      CHECK(inc.checkboxes[i].state_byte == ref.checkboxes[i].state_byte);
      CHECK(inc.checkboxes[i].state == ref.checkboxes[i].state);
    }

    REQUIRE(inc.blocks.size() == ref.blocks.size());
    for (size_t i = 0; i < ref.blocks.size(); ++i) {
      INFO("block[" << i << "]");
      CHECK(inc.blocks[i].start_line == ref.blocks[i].start_line);
      CHECK(inc.blocks[i].end_line == ref.blocks[i].end_line);
      CHECK(inc.blocks[i].content_start_line == ref.blocks[i].content_start_line);
      CHECK(inc.blocks[i].content_end_line == ref.blocks[i].content_end_line);
      CHECK(inc.blocks[i].block_type == ref.blocks[i].block_type);
      CHECK(inc.blocks[i].language == ref.blocks[i].language);
      CHECK(inc.blocks[i].header_args == ref.blocks[i].header_args);
    }

    REQUIRE(inc.highlights.size() == ref.highlights.size());
    for (size_t i = 0; i < ref.highlights.size(); ++i) {
      INFO("highlight[" << i << "]");
      CHECK(inc.highlights[i].start_byte == ref.highlights[i].start_byte);
      CHECK(inc.highlights[i].end_byte == ref.highlights[i].end_byte);
      CHECK(inc.highlights[i].kind == ref.highlights[i].kind);
    }
  };

  const std::string initial =
      "#+TITLE: Incremental Equivalence Torture\n"
      "#+TODO: TODO WIP | DONE\n"
      "\n"
      "* USER First section :dev:\n"
      ":PROPERTIES:\n"
      ":ID: s-1\n"
      ":THREAD: new\n"
      ":END:\n"
      "Plain paragraph line one with *bold* and https://example.com.\n"
      "Plain paragraph line two for fast typing.\n"
      "\n"
      "\n"
      "\n"
      "\n"
      "* WIP Second section\n"
      "#+ATTR_ORG: :width 400\n"
      "[[file:diagram.png]] caption text\n"
      "\n"
      "- [ ] Task alpha :: description term\n"
      "unindented line right after list\n"
      "\n"
      "#+begin_src cpp\n"
      "int square(int x) { return x * x; }\n"
      "#+end_src\n"
      "\n"
      "#+begin_quote\n"
      "Quoted *emphasis* line.\n"
      "#+end_quote\n"
      "\n"
      "| col1 | col2 |\n"
      "|------+------|\n"
      "| a    | b    |\n"
      "\n"
      "See footnote [fn:1] and inline $a+b$.\n"
      "\n"
      "[fn:1] Footnote body line.\n"
      "Footnote continuation line.\n"
      "\n"
      "* ASSISTANT Third section\n"
      ":THINKING:\n"
      "thought 1\n"
      "thought 2\n"
      ":END:\n"
      "Final tail paragraph.\n";

  OrgSyntax inc;
  inc.Parse(initial);

  auto apply_and_verify = [&](uint32_t s, uint32_t e, std::string_view rep,
                              const std::string& label) {
    const OrgSnapshot& got = inc.ReplaceRange(s, e, rep);
    OrgSyntax fresh;
    const OrgSnapshot& expected = fresh.Parse(got.source);
    expect_identical(got, expected, label);
  };

  auto replace_substr = [&](std::string_view needle, std::string_view rep,
                            const std::string& label) {
    const size_t pos = inc.Snapshot().source.find(needle);
    REQUIRE(pos != std::string::npos);
    apply_and_verify(static_cast<uint32_t>(pos),
                     static_cast<uint32_t>(pos + needle.size()), rep, label);
  };

  // 1. Tier-1 single-line plain typing, Cyrillic, inline markup, link edits.
  replace_substr("fast typing.", "fast typing! Привет", "tier1 plain+cyrillic");
  replace_substr("Привет", "*Привет* /мир/ ~code~", "tier1 inline emphasis");
  replace_substr("~code~", "https://orgmode.org", "tier1 bare url");
  replace_substr("https://orgmode.org", "plain again", "tier1 remove url");
  replace_substr("plain again", "", "tier1 delete partial line");

  // 2. Pending Tier-1 edits followed by structural Tier-2 edit in another section.
  replace_substr("thought 2", "thought 2\nthought 3", "tier2 after pending edits");

  // 3. Blank <-> non-blank transition inside trailing blank lines of First section.
  {
    const size_t pos = inc.Snapshot().source.find("\n\n\n\n* WIP");
    REQUIRE(pos != std::string::npos);
    apply_and_verify(static_cast<uint32_t>(pos + 3),
                     static_cast<uint32_t>(pos + 3), "woke up blank line",
                     "blank->nonblank grows section fold");
    replace_substr("woke up blank line", "",
                   "nonblank->blank shrinks section fold");
  }

  // 4. Listitem indentation toggle creating/removing FoldKind::ListItem.
  replace_substr("unindented line right after list",
                 "  unindented line right after list",
                 "indent into listitem continuation");
  replace_substr("  unindented line right after list",
                 "unindented line right after list",
                 "dedent out of listitem continuation");

  // 5. Code block interior edit + second edit outside (LRU cache hit).
  replace_substr("return x * x;", "return x * x + 1;", "edit inside cpp src");
  replace_substr("Final tail paragraph.", "Final tail paragraph edited.",
                 "tier1 edit after cpp edit");

  // 6. Insert sibling headline splitting section fold, then delete it.
  replace_substr("Plain paragraph line two for ",
                 "* Inserted sibling\nPlain paragraph line two for ",
                 "insert sibling headline");
  replace_substr("* Inserted sibling\n", "", "delete sibling headline");

  // 7. #+ATTR_ORG directive edit and editing paragraph with [[file:...]].
  replace_substr("#+ATTR_ORG: :width 400", "#+ATTR_ORG: :width 640",
                 "change ATTR_ORG width");
  replace_substr("caption text", "updated caption",
                 "edit paragraph under ATTR_ORG");

  // 8. #+TODO directive edit.
  replace_substr("#+TODO: TODO WIP | DONE", "#+TODO: TODO REVIEW | DONE",
                 "change #+TODO keywords");

  // 9. :THREAD: property toggle inside :PROPERTIES: drawer.
  replace_substr(":THREAD: new", ":THREAD: old", "disable :THREAD: new");
  replace_substr(":THREAD: old", ":THREAD: new", "re-enable :THREAD: new");

  // 10. Checkbox, table, footnote, hr, multi-line formula (non-empty & empty).
  replace_substr("- [ ] Task alpha", "- [X] Task alpha", "toggle checkbox");
  replace_substr("| a    | b    |", "| *a*  | b2   |", "edit table cell");
  replace_substr("Footnote continuation line.",
                 "Footnote continuation edited.", "edit fndef description");
  replace_substr("Final tail paragraph edited.", "-----",
                 "turn plain line into hr");
  replace_substr("-----", "$$\nE = mc^2\n$$", "multiline display formula");
  replace_substr("E = mc^2", "   ", "empty multiline display formula");
  replace_substr("$$\n   \n$$", "Back to plain text.", "remove display formula");

  // 11. Append after final newline (creates a new line) and trim back.
  {
    const uint32_t eof = static_cast<uint32_t>(inc.Snapshot().source.size());
    apply_and_verify(eof, eof, "EOF line without newline", "append after eof nl");
    apply_and_verify(eof, static_cast<uint32_t>(inc.Snapshot().source.size()),
                     "", "remove eof line");
  }

  // 12. Hermetic multi-section differential test (mirrors real session editing).
  {
    std::string synth;
    synth.reserve(8192);
    synth += "#+TITLE: Synthetic Session\n#+MODEL: test-model\n\n";
    for (int s = 1; s <= 12; ++s) {
      synth += "* Topic " + std::to_string(s) + "\n";
      synth += "** USER Question " + std::to_string(s) + "\n";
      synth += ":PROPERTIES:\n:ID: u-" + std::to_string(s) + "\n:END:\n";
      synth += "Prompt paragraph " + std::to_string(s) + " with *bold* and =code=.\n\n";
      synth += "** ASSISTANT Answer " + std::to_string(s) + "\n";
      synth += ":PROPERTIES:\n:ID: a-" + std::to_string(s) + "\n:STATUS: done\n:END:\n";
      synth += ":THINKING:\nStep " + std::to_string(s) + " reasoning.\n:END:\n";
      synth += "Reply line " + std::to_string(s) + ".\n";
      synth += "**** Skipped Deep Heading " + std::to_string(s) + "\n";
      synth += "#+begin_src cpp\nint x" + std::to_string(s) + " = " +
               std::to_string(s) + ";\n#+end_src\n\n";
    }
    OrgSyntax synth_inc;
    synth_inc.Parse(synth);

    auto synth_edit = [&](uint32_t s, uint32_t e, std::string_view rep,
                          const std::string& label) {
      const OrgSnapshot& got = synth_inc.ReplaceRange(s, e, rep);
      OrgSyntax fresh;
      const OrgSnapshot& expected = fresh.Parse(got.source);
      expect_identical(got, expected, label);
    };

    const size_t mid = synth_inc.Snapshot().source.size() / 2;
    const size_t nl = synth_inc.Snapshot().source.find('\n', mid);
    REQUIRE(nl != std::string::npos);
    const uint32_t ins_pos = static_cast<uint32_t>(nl + 1);
    const std::string branch =
        "*** USER Draft branch\n"
        ":PROPERTIES:\n"
        ":ID: diff-test-1\n"
        ":END:\n"
        "hello world\n";
    synth_edit(ins_pos, ins_pos, branch, "synth insert branch");
    const uint32_t word_pos =
        static_cast<uint32_t>(synth_inc.Snapshot().source.find("hello world"));
    synth_edit(word_pos + 5, word_pos + 5, "!", "synth tier1 char 1");
    synth_edit(word_pos + 6, word_pos + 6, " мир", "synth tier1 cyrillic");
    synth_edit(word_pos + 6, word_pos + 13, " *bold*", "synth tier1 bold");
    synth_edit(word_pos + 5, word_pos + 5, "\nsecond line", "synth tier2 newline");
    synth_edit(ins_pos,
               ins_pos + static_cast<uint32_t>(branch.size() + 20), "",
               "synth undo branch");
  }

  // 13. Consecutive OrgViewModel fast single-line layout patches (WITHOUT
  // resetting layout between keystrokes) match a fresh full EnsureLayout,
  // including skipped-level headings.
  {
    const std::string doc =
        "* USER Edit layout\n"
        "**** Skipped deep block\n"
        "short line\n"
        "\n"
        "| colA | colB |\n"
        "|------+------|\n"
        "| x    | y    |\n"
        "* ASSISTANT Tail\n"
        "tail body\n";
    OrgViewModel vm;
    vm.SetSource(doc, /*apply_default_folds=*/false);
    const uint32_t s = static_cast<uint32_t>(doc.find("short line"));
    const uint32_t e = s + 10;
    REQUIRE(vm.BeginInlineEdit(s, e, e, 24, 15));

    auto verify_against_fresh = [&](const std::string& label) {
      INFO(label);
      const auto patched_rows = vm.Rows(24);
      OrgViewModel fresh;
      fresh.SetSource(vm.Snapshot().source, /*apply_default_folds=*/false);
      REQUIRE(fresh.BeginInlineEdit(s, s + static_cast<uint32_t>(vm.EditedText().size()),
                                    vm.CaretByte(), 24, 15));
      const auto full_rows = fresh.Rows(24);
      REQUIRE(patched_rows.size() == full_rows.size());
      for (size_t i = 0; i < full_rows.size(); ++i) {
        CHECK(patched_rows[i].source_line == full_rows[i].source_line);
        CHECK(patched_rows[i].byte_start == full_rows[i].byte_start);
        CHECK(patched_rows[i].byte_end == full_rows[i].byte_end);
        CHECK(patched_rows[i].continuation == full_rows[i].continuation);
        CHECK(patched_rows[i].guide_levels == full_rows[i].guide_levels);
        CHECK(patched_rows[i].guide_present_mask ==
              full_rows[i].guide_present_mask);
        CHECK(patched_rows[i].indent_cols == full_rows[i].indent_cols);
        CHECK(patched_rows[i].table_row_idx == full_rows[i].table_row_idx);
      }
    };

    // Type consecutive characters across multiple wrap transitions without invalidating vm.
    int step = 0;
    for (std::string_view ch : {" ", "w", "o", "r", "d", " ", "п", "р", "и", "в", "е", "т", " ", "w", "r", "a", "p", "p", "e", "d"}) {
      REQUIRE(vm.HandleEditEvent(ftxui::Event::Character(std::string(ch)), 24, 15));
      verify_against_fresh("type step " + std::to_string(++step));
    }
    for (int i = 0; i < 12; ++i) {
      REQUIRE(vm.HandleEditEvent(ftxui::Event::Backspace, 24, 15));
      verify_against_fresh("backspace step " + std::to_string(i));
    }
    vm.EndInlineEdit();
  }
}

TEST_CASE("OrgViewModel omits phantom vertical guides for skipped heading levels",
          "[ftxui-org][indent-guides]") {
  const std::string doc =
      "* ASSISTANT Reply\n"
      "**** Deep intro\n"
      "intro body\n"
      "** Section A\n"
      "body A\n"
      "**** Deep leaf\n"
      "leaf line 1\n"
      "\n"
      "leaf line 2\n"
      "\n"
      "** TOOL Done\n";

  OrgViewModel model;
  model.SetSource(doc, /*apply_default_folds=*/false);
  // Mark all headlines in the ASSISTANT block read-only (as orgness does).
  model.SetReadonlyHeadlineLines({0, 1, 3, 5, 10});

  auto row_text = [](const ftxui::Screen& scr, int y, int w) {
    std::string out;
    for (int x = 0; x < w; ++x) {
      out += scr.PixelAt(x, y).character;
    }
    while (!out.empty() && out.back() == ' ') {
      out.pop_back();
    }
    return out;
  };

  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                      ftxui::Dimension::Fixed(12));
  ftxui::Render(screen, model.Render(60, 12, /*focused=*/true));

  // Level 1 -> Level 4 skips levels 2 and 3: compact directly under Level 1
  // with zero blank gap columns and no phantom "┃" bars.
  CHECK(row_text(screen, 0, 60) == "* {ASSISTANT} Reply");
  CHECK(row_text(screen, 1, 60) == "┃ * Deep intro");
  CHECK(row_text(screen, 2, 60) == "┃ ┃ intro body");

  // Level 2 opens cleanly under Level 1.
  CHECK(row_text(screen, 3, 60) == "┃ * Section A");
  CHECK(row_text(screen, 4, 60) == "┃ ┃ body A");

  // Level 2 -> Level 4 skips level 3: compact directly under Level 2.
  CHECK(row_text(screen, 5, 60) == "┃ ┃ * Deep leaf");
  CHECK(row_text(screen, 6, 60) == "┃ ┃ ┃ leaf line 1");
  CHECK(row_text(screen, 7, 60) == "┃ ┃ ┃");
  CHECK(row_text(screen, 8, 60) == "┃ ┃ ┃ leaf line 2");
  // Blank separator before sibling "** TOOL Done" closes both Level 4 & Level 2.
  CHECK(row_text(screen, 9, 60) == "┃");
  CHECK(row_text(screen, 10, 60) == "┃ * {TOOL} Done");

  // Every visible "┃" inside the read-only ASSISTANT block must be read-only gray.
  const auto ro_gray = ftxui::Color::RGB(140, 146, 158);
  for (int y = 1; y <= 10; ++y) {
    for (int x = 0; x < 10; ++x) {
      if (screen.PixelAt(x, y).character == "┃") {
        CHECK(screen.PixelAt(x, y).foreground_color == ro_gray);
      }
    }
  }

  // Narrow mode (indent_base_level = 2) keeps skipped-level compaction aligned.
  model.SetIndentBaseLevel(2);
  auto narrowed = ftxui::Screen::Create(ftxui::Dimension::Fixed(60),
                                        ftxui::Dimension::Fixed(12));
  ftxui::Render(narrowed, model.Render(60, 12, /*focused=*/true));
  CHECK(row_text(narrowed, 3, 60) == "* Section A");
  CHECK(row_text(narrowed, 5, 60) == "┃ * Deep leaf");
  CHECK(row_text(narrowed, 6, 60) == "┃ ┃ leaf line 1");
}

TEST_CASE("OrgSyntax THINKING drawer fast path and OrgViewModel streaming fast paths match fresh parse/layout",
          "[ftxui-org][streaming][fast-path]") {
  const std::string base_doc =
      "* USER Question\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Ask something\n\n"
      "* ASSISTANT THINKING\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":STATUS: running\n"
      ":END:\n"
      ":THINKING:\n"
      "Initial thought\n"
      ":END:\n\n"
      "* USER Later section\n"
      "| k | v |\n"
      "|---+---|\n"
      "| a | 1 |\n"
      "[[https://example.com][link]] and $x^2$\n";

  // 1. OrgSyntax::ReplaceRange inside :THINKING: matches fresh OrgSyntax::Parse
  // across single-line append, multi-line insert before :END:, blank line,
  // deletion, and subsequent structural edit (pending_edits replay).
  {
    OrgSyntax inc;
    inc.Parse(base_doc);

    auto check_snap_eq = [&](const std::string& label) {
      INFO(label);
      const OrgSnapshot& got = inc.Snapshot();
      OrgSyntax fresh;
      const OrgSnapshot& exp = fresh.Parse(got.source);
      REQUIRE(got.source == exp.source);
      REQUIRE(got.line_starts == exp.line_starts);
      REQUIRE(got.line_ends == exp.line_ends);
      REQUIRE(got.headline_lines == exp.headline_lines);
      REQUIRE(got.new_thread_lines == exp.new_thread_lines);
      REQUIRE(got.hr_lines == exp.hr_lines);
      REQUIRE(got.folds.size() == exp.folds.size());
      for (size_t i = 0; i < exp.folds.size(); ++i) {
        CHECK(got.folds[i].kind == exp.folds[i].kind);
        CHECK(got.folds[i].start_line == exp.folds[i].start_line);
        CHECK(got.folds[i].end_line == exp.folds[i].end_line);
        CHECK(got.folds[i].name == exp.folds[i].name);
      }
      REQUIRE(got.blocks.size() == exp.blocks.size());
      REQUIRE(got.links.size() == exp.links.size());
      for (size_t i = 0; i < exp.links.size(); ++i) {
        CHECK(got.links[i].line == exp.links[i].line);
        CHECK(got.links[i].start_byte == exp.links[i].start_byte);
        CHECK(got.links[i].end_byte == exp.links[i].end_byte);
      }
      REQUIRE(got.formulas.size() == exp.formulas.size());
      for (size_t i = 0; i < exp.formulas.size(); ++i) {
        CHECK(got.formulas[i].line == exp.formulas[i].line);
        CHECK(got.formulas[i].start_byte == exp.formulas[i].start_byte);
        CHECK(got.formulas[i].end_byte == exp.formulas[i].end_byte);
      }
      REQUIRE(got.highlights.size() == exp.highlights.size());
      for (size_t i = 0; i < exp.highlights.size(); ++i) {
        CHECK(got.highlights[i].start_byte == exp.highlights[i].start_byte);
        CHECK(got.highlights[i].end_byte == exp.highlights[i].end_byte);
        CHECK(got.highlights[i].kind == exp.highlights[i].kind);
      }
    };

    // Append onto the existing thinking line (single-line fast path).
    uint32_t p = static_cast<uint32_t>(
        inc.Snapshot().source.find("Initial thought") + 15);
    inc.ReplaceRange(p, p, " with more detail");
    check_snap_eq("thinking single-line append");

    // Insert multiple lines + blank line right before :END:.
    uint32_t end_pos = static_cast<uint32_t>(
        inc.Snapshot().source.rfind(":END:\n\n* USER Later"));
    inc.ReplaceRange(end_pos, end_pos, "\nSecond paragraph\nThird line\n");
    check_snap_eq("thinking multi-line insert before :END:");

    // Delete across lines inside :THINKING:.
    uint32_t del_s = static_cast<uint32_t>(
        inc.Snapshot().source.find("Second paragraph"));
    uint32_t del_e =
        static_cast<uint32_t>(inc.Snapshot().source.find("Third line"));
    inc.ReplaceRange(del_s, del_e, "Replaced ");
    check_snap_eq("thinking cross-line replace");

    // Fail-closed fallback + pending_edits replay: change THINKING -> STREAMING
    // and add streamed answer text outside the drawer.
    uint32_t hdr = static_cast<uint32_t>(
        inc.Snapshot().source.find("THINKING\n"));
    inc.ReplaceRange(hdr, hdr + 8, "STREAMING");
    check_snap_eq("structural edit replays pending thinking edits");
  }

  // 2. OrgViewModel Fast Path A (folded :THINKING:) and Fast Path B (unfolded
  // streaming plain line without editing_) match fresh EnsureLayout.
  auto verify_vm_matches_fresh = [](OrgViewModel& vm,
                                    bool folded_thinking,
                                    int width,
                                    const std::string& label) {
    INFO(label);
    const auto got_rows = vm.Rows(width);
    OrgViewModel fresh;
    fresh.SetSource(vm.Snapshot().source, /*apply_default_folds=*/true);
    fresh.SetDrawerFolded("THINKING", folded_thinking);
    const auto exp_rows = fresh.Rows(width);
    REQUIRE(got_rows.size() == exp_rows.size());
    for (size_t i = 0; i < exp_rows.size(); ++i) {
      CHECK(got_rows[i].source_line == exp_rows[i].source_line);
      CHECK(got_rows[i].byte_start == exp_rows[i].byte_start);
      CHECK(got_rows[i].byte_end == exp_rows[i].byte_end);
      CHECK(got_rows[i].continuation == exp_rows[i].continuation);
      CHECK(got_rows[i].is_folded == exp_rows[i].is_folded);
      CHECK(got_rows[i].guide_levels == exp_rows[i].guide_levels);
      CHECK(got_rows[i].indent_cols == exp_rows[i].indent_cols);
      CHECK(got_rows[i].table_row_idx == exp_rows[i].table_row_idx);
    }
  };

  {
    OrgViewModel vm;
    vm.SetSource(base_doc, /*apply_default_folds=*/true);
    vm.SetDrawerFolded("THINKING", true);
    (void)vm.Rows(40);
    // Repeated no-op fold/readonly calls keep layout intact.
    vm.SetDrawerFolded("THINKING", true);
    vm.SetReadonlyHeadlineLines({6});
    vm.SetReadonlyHeadlineLines({6});

    for (int i = 0; i < 6; ++i) {
      const uint32_t end_pos = static_cast<uint32_t>(
          vm.Snapshot().source.rfind(":END:\n\n* USER Later"));
      vm.ReplaceRange(end_pos, end_pos,
                      "Thought line " + std::to_string(i) + "\n");
      verify_vm_matches_fresh(vm, /*folded_thinking=*/true, 40,
                              "folded thinking insert " + std::to_string(i));
    }

    // Unfold :THINKING: and stream onto a single visible line (Fast Path B).
    vm.SetDrawerFolded("THINKING", false);
    (void)vm.Rows(30);
    for (std::string_view tok :
         {" alpha", " beta", " gamma", " delta", " epsilon", " zeta"}) {
      const uint32_t pos = static_cast<uint32_t>(
          vm.Snapshot().source.find("Initial thought") + 15);
      vm.ReplaceRange(pos, pos, tok);
      verify_vm_matches_fresh(vm, /*folded_thinking=*/false, 30,
                              "unfolded single-line stream " +
                                  std::string(tok));
    }
  }
}

TEST_CASE("OrgViewModel tmux-style mouse drag selection highlights, copies on release, clears immediately, and preserves plain clicks",
          "[ftxui-org][selection][mouse]") {
  const auto make_mouse = [](ftxui::Mouse::Button btn,
                             ftxui::Mouse::Motion motion,
                             int x,
                             int y) {
    ftxui::Mouse m;
    m.button = btn;
    m.motion = motion;
    m.x = x;
    m.y = y;
    return ftxui::Event::Mouse("", m);
  };
  const ftxui::Color sel_bg = ftxui::Color::RGB(52, 86, 128);

  // 1. Forward & backward drag on ASCII and Cyrillic, live highlight, immediate
  // copy-and-clear on release, fast flick drag, and Esc cancellation.
  {
    const std::string doc =
        "Hello world!\n"
        "Привет мир!\n";
    OrgViewModel model;
    model.SetSource(doc, /*apply_default_folds=*/false);

    std::vector<std::string> copied;
    OrgViewCallbacks cbs;
    cbs.on_copy_selection = [&](const std::string& s) { copied.push_back(s); };
    auto comp = MakeOrgView({
        .model = &model,
        .callbacks = cbs,
        .width = [] { return 40; },
        .height = [] { return 6; },
        .focused = [] { return true; },
    });

    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(40),
                                        ftxui::Dimension::Fixed(6));
    ftxui::Render(screen, comp->Render());

    // Press on 'H' (0,0) -> pending drag, no selection highlight yet.
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 0, 0)));
    CHECK(model.IsViewSelecting());
    CHECK_FALSE(model.HasViewSelection());

    // Drag to 'o' (4,0) -> inclusive cell selection "Hello" with sel_bg.
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Moved, 4, 0)));
    CHECK(model.HasViewSelection());
    CHECK(model.ExtractViewSelectedText() == "Hello");

    auto mid_screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(40),
                                            ftxui::Dimension::Fixed(6));
    ftxui::Render(mid_screen, comp->Render());
    for (int x = 0; x <= 4; ++x) {
      CHECK(mid_screen.PixelAt(x, 0).background_color == sel_bg);
    }
    CHECK(mid_screen.PixelAt(5, 0).background_color != sel_bg);

    // Release -> copies "Hello" and immediately clears selection (tmux style).
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Released, 4, 0)));
    CHECK_FALSE(model.IsViewSelecting());
    CHECK_FALSE(model.HasViewSelection());
    REQUIRE(copied.size() == 1);
    CHECK(copied.back() == "Hello");

    auto post_screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(40),
                                             ftxui::Dimension::Fixed(6));
    ftxui::Render(post_screen, comp->Render());
    CHECK(post_screen.PixelAt(0, 0).background_color != sel_bg);

    // Backward drag (right-to-left) over Cyrillic "Привет" (cols 5 -> 0).
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 5, 1)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Moved, 0, 1)));
    CHECK(model.ExtractViewSelectedText() == "Привет");
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Released, 0, 1)));
    CHECK_FALSE(model.HasViewSelection());
    REQUIRE(copied.size() == 2);
    CHECK(copied.back() == "Привет");

    // Fast flick drag (Pressed -> Released at different col with no Moved).
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 6, 0)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Released, 10, 0)));
    REQUIRE(copied.size() == 3);
    CHECK(copied.back() == "world");
    CHECK_FALSE(model.HasViewSelection());

    // Escape mid-drag cancels without copying.
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 0, 0)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Moved, 3, 0)));
    CHECK(model.HasViewSelection());
    CHECK(comp->OnEvent(ftxui::Event::Escape));
    CHECK_FALSE(model.IsViewSelecting());
    CHECK_FALSE(model.HasViewSelection());
    CHECK(copied.size() == 3);
  }

  // 2. Wrapped indented paragraph, concealed links, folded :PROPERTIES:, and
  // pretty tables: skips indent guides & hidden lines, never fires link on drag,
  // and preserves plain click to follow link / toggle fold.
  {
    const std::string doc =
        "* Heading\n"
        ":PROPERTIES:\n"
        ":ID: secret-hidden-id\n"
        ":END:\n"
        "See [[https://example.com][Docs]] here.\n"
        "Alpha beta gamma delta epsilon zeta eta theta.\n"
        "| Name | Val |\n"
        "|---+---|\n"
        "| Foo | Bar |\n";
    OrgViewModel model;
    model.SetSource(doc, /*apply_default_folds=*/true);

    std::vector<std::string> copied;
    std::string followed;
    OrgViewCallbacks cbs;
    cbs.on_copy_selection = [&](const std::string& s) { copied.push_back(s); };
    cbs.on_follow_link = [&](const LinkSpan& l) { followed = l.target; };
    auto comp = MakeOrgView({
        .model = &model,
        .callbacks = cbs,
        .width = [] { return 30; },
        .height = [] { return 12; },
        .focused = [] { return true; },
    });
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(30),
                                        ftxui::Dimension::Fixed(12));
    ftxui::Render(screen, comp->Render());

    // Visual rows under width=30 with indent_step=2:
    // row 0: "* Heading"
    // row 1: "│ :PROPERTIES:..." (indent=2; lines 2..3 hidden)
    // row 2: "│ See Docs here." (indent=2; concealed link)
    // row 3: "│ Alpha beta gamma delta" (wrapped line)
    // row 4: "│ epsilon zeta eta theta." (continuation row)
    // row 5..7: pretty table
    const auto& rows = model.Rows(30);
    REQUIRE(rows.size() >= 8);
    CHECK(rows[2].indent_cols == 2);
    CHECK(rows[3].source_line == rows[4].source_line);

    // Drag across concealed link on row 2 ("See Docs here.") -> must NOT follow
    // link, and must copy clean visible text without [[url][ ]].
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 2, 2)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Moved, 15, 2)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Released, 15, 2)));
    CHECK(followed.empty());
    REQUIRE(copied.size() == 1);
    CHECK(copied.back() == "See Docs here.");

    // Plain click (no drag) on "Docs" (col 6, row 2) -> follows link, no copy.
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 6, 2)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Released, 6, 2)));
    CHECK(followed == "https://example.com");
    CHECK(copied.size() == 1);

    // Drag across wrapped paragraph rows 3 -> 4 -> continuous unwrapped text,
    // zero indent guides ("│ ").
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 2, 3)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Moved, 26, 4)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Released, 26, 4)));
    REQUIRE(copied.size() == 2);
    CHECK(copied.back() == "Alpha beta gamma delta epsilon zeta eta theta.");

    // Drag from row 0 ("Heading") across folded :PROPERTIES: to row 2 ("See")
    // -> must NOT include hidden ":ID: secret-hidden-id" or ":END:".
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 2, 0)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Moved, 4, 2)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Released, 4, 2)));
    REQUIRE(copied.size() == 3);
    CHECK(copied.back().find("secret-hidden-id") == std::string::npos);
    CHECK(copied.back().find(":END:") == std::string::npos);
    CHECK(copied.back() == "Heading\n:PROPERTIES:\nSee");

    // Drag across pretty table cells on row 5 ("│ Name │ Val │"): find visual
    // row of "| Foo | Bar |" and drag across "Foo" and "Bar".
    int foo_vrow = -1;
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
      if (model.Snapshot().LineText(rows[static_cast<size_t>(i)].source_line) ==
          "| Foo | Bar |") {
        foo_vrow = i;
        break;
      }
    }
    REQUIRE(foo_vrow >= 0);
    // indent(2) + "│ "(2) -> "Foo" starts at col 4, "Bar" ends around col 13.
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 4, foo_vrow)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Moved, 13, foo_vrow)));
    auto tbl_screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(30),
                                            ftxui::Dimension::Fixed(12));
    ftxui::Render(tbl_screen, comp->Render());
    CHECK(tbl_screen.PixelAt(4, foo_vrow).background_color == sel_bg);
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Released, 13, foo_vrow)));
    REQUIRE(copied.size() == 4);
    CHECK(copied.back() == "Foo | Bar");

    // Plain click on row 0 twice: first selects row 0, second folds Heading.
    CHECK_FALSE(model.IsLineFolded(0));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 2, 0)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Released, 2, 0)));
    CHECK(model.CursorVisualRow() == 0);
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 2, 0)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Released, 2, 0)));
    CHECK(model.IsLineFolded(0));
  }

  // 3. Wheel scroll while holding drag extends selection below initial viewport.
  {
    std::string doc;
    for (int i = 0; i < 12; ++i) {
      doc += "Line " + std::to_string(i) + "\n";
    }
    OrgViewModel model;
    model.SetSource(doc, /*apply_default_folds=*/false);

    std::string copied;
    OrgViewCallbacks cbs;
    cbs.on_copy_selection = [&](const std::string& s) { copied = s; };
    auto comp = MakeOrgView({
        .model = &model,
        .callbacks = cbs,
        .width = [] { return 30; },
        .height = [] { return 4; },
        .focused = [] { return true; },
    });
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(30),
                                        ftxui::Dimension::Fixed(4));
    ftxui::Render(screen, comp->Render());

    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Pressed, 0, 0)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Moved, 5, 3)));
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::WheelDown, ftxui::Mouse::Pressed, 5, 3)));
    CHECK(model.ScrollY() > 0);
    CHECK(comp->OnEvent(
        make_mouse(ftxui::Mouse::Left, ftxui::Mouse::Released, 5, 3)));
    CHECK(copied.find("Line 0") != std::string::npos);
    CHECK(copied.find("Line 6") != std::string::npos);
    CHECK_FALSE(model.HasViewSelection());
  }
}

TEST_CASE("Review Wave 2 ftxui-org: EOF trailing newline incremental edit, combining UTF-8 selection, and CollectTodoKeywords skips code blocks",
          "[ftxui-org][syntax][regression]") {
  // 1. Incremental append right at EOF after a trailing '\n' matches fresh Parse.
  {
    OrgSyntax inc;
    inc.Parse("* First\nhello\n");
    const uint32_t eof = static_cast<uint32_t>(inc.Snapshot().source.size());
    inc.ReplaceRange(eof, eof, "* Second\nworld\n");
    OrgSyntax fresh;
    fresh.Parse(inc.Snapshot().source);
    CHECK(inc.Snapshot().headline_lines == fresh.Snapshot().headline_lines);
    CHECK(inc.Snapshot().folds.size() == fresh.Snapshot().folds.size());
    CHECK(inc.Snapshot().highlights.size() == fresh.Snapshot().highlights.size());
  }

  // 2. Zero-width combining mark (e + U+0301 + x) occupies 1 cell for 'e\u0301'
  // and places 'x' at column 1 without +1 column shift.
  {
    OrgViewModel vm;
    vm.SetSource("e\xCC\x81x\n", /*apply_default_folds=*/false);
    REQUIRE(vm.BeginViewSelectionAt(0, 1, 20));
    REQUIRE(vm.ExtendViewSelectionTo(0, 1, 20));
    CHECK(vm.ExtractViewSelectedText() == "x");
    vm.ClearViewSelection();
    REQUIRE(vm.BeginViewSelectionAt(0, 0, 20));
    REQUIRE(vm.ExtendViewSelectionTo(0, 0, 20));
    CHECK(vm.ExtractViewSelectedText() == "e\xCC\x81");
  }

  // 3. CollectTodoKeywords ignores #+TODO: lines inside #+begin_src blocks.
  {
    OrgSyntax syn;
    syn.Parse(
        "* Notes\n"
        "#+begin_src org\n"
        "#+TODO: FAKEKW | FAKEDONE\n"
        "#+end_src\n"
        "* FAKEKW should not highlight as TODO\n");
    bool saw_todo_hl = false;
    for (const auto& hl : syn.Snapshot().highlights) {
      if (hl.kind == HighlightKind::TodoKeyword) {
        saw_todo_hl = true;
      }
    }
    CHECK_FALSE(saw_todo_hl);
  }
}
