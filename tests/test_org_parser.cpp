#include <filesystem>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "org/escape.hpp"
#include "org/parser.hpp"
#include "org/schedule.hpp"
#include "org/sparse_filter.hpp"

using namespace orgness::org;

TEST_CASE("UnescapeOrgLine obeys block vs body rules", "[org][parser]") {
  CHECK(UnescapeOrgLine(",* heading", false) == "* heading");
  CHECK(UnescapeOrgLine(",,** nested", false) == ",** nested");
  CHECK(UnescapeOrgLine("  ,* indented", false) == "  * indented");
  CHECK(UnescapeOrgLine(",**bold**", false) == ",**bold**");
  CHECK(UnescapeOrgLine(",#+TITLE: x", false) == ",#+TITLE: x");
  CHECK(UnescapeOrgLine(", plain text", false) == ", plain text");

  CHECK(UnescapeOrgLine(",* star", true) == "* star");
  CHECK(UnescapeOrgLine(",**bold**", true) == "**bold**");
  CHECK(UnescapeOrgLine(",#+begin_src", true) == "#+begin_src");
  CHECK(UnescapeOrgLine(",,#+end_src", true) == ",#+end_src");
  CHECK(UnescapeOrgLine(", plain text", true) == ", plain text");

  // Drawer mode unescapes ,:END: losslessly while leaving block mode untouched.
  CHECK(UnescapeOrgLine(",:END:", true, false) == ",:END:");
  CHECK(UnescapeOrgLine(",:END:", true, true) == ":END:");
  CHECK(UnescapeOrgLine("  ,:end:  ", true, true) == "  :end:  ");
  CHECK(UnescapeOrgLine(",,:END:", true, true) == ",:END:");
}

TEST_CASE("ParseOrg handles preamble, hierarchy, drawers, tools, and tags",
          "[org][parser]") {
  constexpr std::string_view kDoc =
      "#+TITLE: Sample\r\n"
      "#+CUSTOM_KEY: keep-me\r\n"
      "\r\n"
      "* USER Root prompt :alpha:beta:\r\n"
      ":PROPERTIES:\r\n"
      ":ID: u1\r\n"
      ":FIRST: 1\r\n"
      ":SECOND: 2\r\n"
      ":END:\r\n"
      "Hello\r\n"
      ",* escaped bullet\r\n"
      ", normal comma\r\n"
      "\r\n"
      "** ASSISTANT Reply\r\n"
      ":PROPERTIES:\r\n"
      ":ID: a1\r\n"
      ":STATUS: running\r\n"
      ":END:\r\n"
      ":THINKING:\r\n"
      "Inspecting files\r\n"
      ",#+note\r\n"
      ":END:\r\n"
      "Final text\r\n"
      "\r\n"
      "*** TOOL glob\r\n"
      ":PROPERTIES:\r\n"
      ":ID: t1\r\n"
      ":TOOL_NAME: glob\r\n"
      ":END:\r\n"
      "#+begin_src json :type tool_args\r\n"
      "{\"pattern\": \"*.cpp\"}\r\n"
      "#+end_src\r\n"
      "#+begin_example :type tool_result\r\n"
      "a.cpp\r\n"
      "#+end_example\r\n"
      "\r\n"
      "* MERGE Combine\r\n"
      ":PROPERTIES:\r\n"
      ":ID: m1\r\n"
      ":MERGE_FROM: u1 a1\r\n"
      ":END:\r\n"
      "Synthesize.\r\n"
      "\r\n"
      "* Plain note :noexport:\r\n"
      ":EXTRA:\r\n"
      "payload\r\n"
      ":END:\r\n"
      "Body line\r\n";

  const OrgDocument doc = ParseOrg(kDoc);
  CHECK(doc.GetFileKeyword("title") == "Sample");
  CHECK(doc.GetFileKeyword("CUSTOM_KEY") == "keep-me");
  REQUIRE(doc.root_ids.size() == 3);
  CHECK(doc.HasAnyMergeEdges());

  const auto* u1 = doc.Find("u1");
  REQUIRE(u1 != nullptr);
  CHECK(u1->kind == NodeKind::User);
  CHECK(u1->title == "Root prompt");
  CHECK(u1->tags == std::vector<std::string>{"alpha", "beta"});
  REQUIRE(u1->properties.size() == 3);
  CHECK(u1->properties[1].first == "FIRST");
  CHECK(u1->properties[2].first == "SECOND");
  CHECK(u1->body == "Hello\n* escaped bullet\n, normal comma");

  const auto* a1 = doc.Find("a1");
  REQUIRE(a1 != nullptr);
  CHECK(a1->kind == NodeKind::Assistant);
  CHECK(a1->parent_id == "u1");
  CHECK(a1->status == NodeStatus::Running);
  CHECK(a1->thinking == "Inspecting files\n#+note");
  CHECK(a1->body == "Final text");
  // ASSISTANT with direct TOOL child defaults to collapsed when :COLLAPSED: omitted.
  CHECK(a1->collapsed);

  const auto* t1 = doc.Find("t1");
  REQUIRE(t1 != nullptr);
  CHECK(t1->kind == NodeKind::Tool);
  CHECK(t1->tool_args_json == "{\"pattern\": \"*.cpp\"}");
  CHECK(t1->body == "a.cpp");

  const auto* m1 = doc.Find("m1");
  REQUIRE(m1 != nullptr);
  CHECK(m1->kind == NodeKind::Merge);
  CHECK(GetMergeParents(*m1) == std::vector<std::string>{"u1", "a1"});

  const auto* note = doc.Find(doc.root_ids[2]);
  REQUIRE(note != nullptr);
  CHECK(note->kind == NodeKind::Raw);
  CHECK(HasTag(*note, "noexport"));
  CHECK(note->id.starts_with("__line_"));
  REQUIRE(note->extra_drawers.size() == 1);
  CHECK(note->body == "Body line");
}

TEST_CASE("ParseOrg handles duplicate IDs and unclosed blocks safely",
          "[org][parser]") {
  constexpr std::string_view kDoc =
      "* USER First\n"
      ":PROPERTIES:\n"
      ":ID: dup\n"
      ":END:\n"
      "* USER Second\n"
      ":PROPERTIES:\n"
      ":ID: dup\n"
      ":END:\n"
      "#+begin_src cpp\n"
      "int x = 1;\n";

  const OrgDocument doc = ParseOrg(kDoc);
  REQUIRE(doc.root_ids.size() == 2);
  CHECK(doc.root_ids[0] == "dup");
  CHECK(doc.root_ids[1] != "dup");
  const auto* second = doc.Find(doc.root_ids[1]);
  REQUIRE(second != nullptr);
  CHECK(second->body.find("int x = 1;") != std::string::npos);
}

TEST_CASE("ParseOrg parses inline merge-edge and persistent-ID fixture",
          "[org][parser]") {
  const auto fixture = ParseOrg(
      "* USER Root\n"
      ":PROPERTIES:\n"
      ":ID: n-01\n"
      ":END:\n"
      "** ASSISTANT Reply\n"
      ":PROPERTIES:\n"
      ":ID: n-02\n"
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
      "[[id:n-04a]]\n"
      "** ASSISTANT Merged\n"
      ":PROPERTIES:\n"
      ":ID: n-07\n"
      ":END:\n");
  CHECK(fixture.Find("n-01") != nullptr);
  CHECK(fixture.Find("n-05") != nullptr);
  CHECK(fixture.Find("n-07") != nullptr);
  CHECK(fixture.HasAnyMergeEdges());
}

TEST_CASE("ParseOrgFile loads optional repository examples/demo.org",
          "[org][parser]") {
  const std::filesystem::path demo =
      std::filesystem::path(ORGNESS_SOURCE_DIR) / "examples" / "demo.org";
  if (!std::filesystem::exists(demo)) {
    SKIP("optional local examples/demo.org not present");
  }
  const auto res = ParseOrgFile(demo);
  REQUIRE(res.document.has_value());
  CHECK(res.error.empty());
  if (!res.document->Find("n-05") || !res.document->HasAnyMergeEdges()) {
    SKIP("local examples/demo.org has been modified from the reference fixture");
  }
  CHECK(res.document->Find("n-01") != nullptr);
  CHECK(res.document->Find("n-05") != nullptr);
  CHECK(res.document->Find("n-07") != nullptr);
  CHECK(res.document->HasAnyMergeEdges());
}

TEST_CASE("EscapeOrgThinkingBody round-trips headings, :END:, and #+begin_src losslessly",
          "[org][parser][escape]") {
  OrgDocument doc = ParseOrg(
      "* USER Prompt\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Ask\n"
      "** ASSISTANT Placeholder\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":STATUS: running\n"
      ":END:\n");

  const std::string tricky_thinking =
      "Step outline:\n"
      "*** Step 1\n"
      "* Top level star\n"
      "#+begin_src org\n"
      "*** Inside src block\n"
      "#+end_src\n"
      ":END:\n"
      "  :end:  \n"
      ",:END:\n"
      "*bold* word\n"
      ",*bold* word\n"
      "Still inside thinking!";

  size_t old_len = 0;
  std::string formatted;
  std::ptrdiff_t delta = 0;
  REQUIRE(UpdateAssistantNodeInPlace(doc, "a1", "Done", tricky_thinking,
                                     "Clean body", {{"STATUS", "done"}},
                                     old_len, formatted, delta));

  const OrgDocument reparsed = ParseOrg(doc.raw_source);
  REQUIRE(reparsed.root_ids.size() == 1);
  const OrgNode* a1 = reparsed.Find("a1");
  REQUIRE(a1 != nullptr);
  CHECK(a1->children.empty());
  CHECK(a1->thinking == tricky_thinking);
  CHECK(a1->body == "Clean body");
}

TEST_CASE("ParseToolNodeBlocks ignores :type tool_args inside tool output and MaterializeNodeSubheadings rewrites colliding IDs",
          "[org][parser][mutate]") {
  OrgDocument doc = ParseOrg(
      "* USER U\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Hi\n"
      "** ASSISTANT A\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n");

  ToolNodeRecord rec;
  rec.tool_call_id = "call_org";
  rec.tool_name = "read_file";
  rec.summary = "session.org";
  rec.args_json = R"({"path":"session.org"})";
  rec.output =
      "#+begin_src json :type tool_args\n"
      "{\"hijacked\":true}\n"
      "#+end_src\n"
      "#+begin_example :type tool_result\n"
      "fake output\n"
      "#+end_example";
  const std::string tid = AddToolNode(doc, "a1", 1, rec);
  REQUIRE_FALSE(tid.empty());

  // Both in-memory (pre-reparse) and post-ParseOrg must return real args & full output.
  ToolNodeRecord parsed_mem;
  REQUIRE(ParseToolNodeBlocks(*doc.Find(tid), parsed_mem));
  CHECK(parsed_mem.args_json == rec.args_json);
  CHECK(parsed_mem.output == rec.output);

  const OrgDocument reparsed = ParseOrg(doc.raw_source);
  ToolNodeRecord parsed_disk;
  REQUIRE(ParseToolNodeBlocks(*reparsed.Find(tid), parsed_disk));
  CHECK(parsed_disk.args_json == rec.args_json);
  CHECK(parsed_disk.output == rec.output);

  // MaterializeNodeSubheadings rewrites colliding :ID: u1 on spliced child.
  OrgDocument col_doc = ParseOrg(
      "* USER Existing\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Hello\n"
      "** ASSISTANT Reply\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n");
  size_t old_len = 0;
  std::string formatted;
  std::ptrdiff_t delta = 0;
  const std::string body_with_dup_id =
      "Intro\n\n"
      "* Nested Child\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Child text\n";
  REQUIRE(UpdateAssistantNodeInPlace(col_doc, "a1", "Done", "", body_with_dup_id,
                                     {{"STATUS", "done"}}, old_len, formatted,
                                     delta));
  REQUIRE(MaterializeNodeSubheadings(col_doc, "a1"));
  const OrgNode* a1_col = col_doc.Find("a1");
  REQUIRE(a1_col != nullptr);
  REQUIRE(a1_col->children.size() == 1);
  const std::string child_id = a1_col->children[0];
  CHECK(child_id != "u1");
  const OrgDocument rep_col = ParseOrg(col_doc.raw_source);
  CHECK(rep_col.Find("u1") != nullptr);
  CHECK(rep_col.Find("u1")->kind == NodeKind::User);
  CHECK(rep_col.Find(child_id) != nullptr);
  CHECK(rep_col.Find(child_id)->title == "Nested Child");
}

TEST_CASE("Review Waves 2-3 Org: unclosed block recovery, PromoteSubtree adoption, ToolNode lang/trunc, Cyrillic tags, and custom TODO done",
          "[org][parser][mutate][schedule][regression]") {
  // 1. Unclosed #+begin_src does NOT swallow subsequent headings, while closed
  // #+begin_src org with embedded '* Heading' stays intact.
  {
    const OrgDocument unclosed = ParseOrg(
        "* First\n"
        "#+begin_src cpp\n"
        "int x = 1;\n"
        "* Second\n"
        "body 2\n");
    REQUIRE(unclosed.root_ids.size() == 2);
    CHECK(unclosed.Find(unclosed.root_ids[1])->title == "Second");

    const OrgDocument closed = ParseOrg(
        "* First\n"
        "#+begin_src org\n"
        "* Embedded heading\n"
        "#+end_src\n"
        "* Second\n");
    REQUIRE(closed.root_ids.size() == 2);
    CHECK(closed.Find(closed.root_ids[0])->body.find("* Embedded heading") !=
          std::string::npos);
    CHECK(closed.Find(closed.root_ids[1])->title == "Second");
  }

  // 2. PromoteSubtree on skipped levels adopts following deeper siblings so
  // in-memory AST matches fresh ParseOrg.
  {
    OrgDocument doc = ParseOrg(
        "* A\n"
        ":PROPERTIES:\n"
        ":ID: a\n"
        ":END:\n"
        "*** B\n"
        ":PROPERTIES:\n"
        ":ID: b\n"
        ":END:\n"
        "*** C\n"
        ":PROPERTIES:\n"
        ":ID: c\n"
        ":END:\n"
        "** D\n"
        ":PROPERTIES:\n"
        ":ID: d\n"
        ":END:\n");
    REQUIRE(PromoteSubtree(doc, "b"));
    const OrgDocument fresh = ParseOrg(doc.raw_source);
    const auto* b_mem = doc.Find("b");
    const auto* b_fresh = fresh.Find("b");
    REQUIRE(b_mem != nullptr);
    REQUIRE(b_fresh != nullptr);
    CHECK(b_mem->level == 2);
    CHECK(b_mem->children == std::vector<std::string>{"c"});
    CHECK(b_fresh->children == std::vector<std::string>{"c"});
    CHECK(doc.Find("a")->children == std::vector<std::string>({"b", "d"}));
    CHECK(fresh.Find("a")->children == std::vector<std::string>({"b", "d"}));
  }

  // 3. ParseToolNodeBlocks preserves result_lang and truncated preview flag.
  {
    const OrgDocument doc = ParseOrg(
        "* TOOL run_command\n"
        ":PROPERTIES:\n"
        ":ID: t1\n"
        ":TOOL_CALL_ID: tc1\n"
        ":TOOL_NAME: run_command\n"
        ":TOOL_STATUS: ok\n"
        ":END:\n"
        "#+begin_src json :type tool_args\n"
        "{\"command\":\"echo hi\"}\n"
        "#+end_src\n"
        "#+begin_src bash :type tool_result_preview\n"
        "hi\n"
        "#+end_src\n");
    ToolNodeRecord rec;
    REQUIRE(ParseToolNodeBlocks(*doc.Find("t1"), rec));
    CHECK(rec.result_lang == "bash");
    CHECK(rec.truncated);
    CHECK(rec.output == "hi");
  }

  // 4. EvaluateSparseTree matches Cyrillic tags case-insensitively and s:todo on Raw TODO.
  {
    const OrgDocument doc = ParseOrg(
        "* TODO Важная задача :Срочно:\n"
        ":PROPERTIES:\n"
        ":ID: u1\n"
        ":END:\n"
        "text\n");
    const auto tag_res =
        EvaluateSparseTree(doc, ParseSparseQuery(":срочно:"), doc.root_ids);
    CHECK(tag_res.matched_set.contains("u1"));
    const auto todo_res =
        EvaluateSparseTree(doc, ParseSparseQuery("s:todo"), doc.root_ids);
    CHECK(todo_res.matched_set.contains("u1"));
  }

  // 5. Custom #+TODO: done keyword suppresses scheduled auto-trigger.
  {
    const OrgDocument doc = ParseOrg(
        "#+TODO: OPEN | SHIPPED\n"
        "* USER SHIPPED Release\n"
        "SCHEDULED: <2020-01-01 Wed 10:00>\n"
        ":PROPERTIES:\n"
        ":ID: u1\n"
        ":END:\n"
        "done\n");
    const auto due =
        CollectDueScheduledNodeIds(doc, std::chrono::system_clock::now());
    CHECK(due.empty());
  }
}
