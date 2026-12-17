#include <catch2/catch_test_macros.hpp>

#include "org/dialogue.hpp"
#include "org/document.hpp"
#include "org/escape.hpp"
#include "org/parser.hpp"

using namespace orgness::org;

namespace {

OrgDocument MakeBranchDoc() {
  return ParseOrg(
      "* USER Root\n"
      ":PROPERTIES:\n"
      ":ID: r\n"
      ":END:\n"
      "** ASSISTANT A\n"
      ":PROPERTIES:\n"
      ":ID: a\n"
      ":END:\n"
      "*** TOOL T1\n"
      ":PROPERTIES:\n"
      ":ID: t1\n"
      ":END:\n"
      "*** USER Branch A\n"
      ":PROPERTIES:\n"
      ":ID: ba\n"
      ":END:\n"
      "*** USER Branch B\n"
      ":PROPERTIES:\n"
      ":ID: bb\n"
      ":THREAD: new\n"
      ":END:\n"
      "* Note :noexport:\n"
      ":PROPERTIES:\n"
      ":ID: note\n"
      ":END:\n");
}

}  // namespace

TEST_CASE("BuildThreadPath keeps trace tools and skips sibling branches",
          "[org][dialogue]") {
  const OrgDocument doc = MakeBranchDoc();
  CHECK(BuildThreadPath(doc, "bb") ==
        std::vector<std::string>{"r", "a", "t1", "bb"});
  CHECK(BuildThreadPath(doc, "note") == std::vector<std::string>{"note"});
  CHECK(BuildThreadPath(doc, "missing").empty());
}

TEST_CASE("BuildThreadPath follows linear sibling context and THREAD new barrier",
          "[org][dialogue]") {
  const OrgDocument doc = ParseOrg(
      "* Topic\n"
      ":PROPERTIES:\n"
      ":ID: top\n"
      ":END:\n"
      "** USER Q1\n"
      ":PROPERTIES:\n"
      ":ID: q1\n"
      ":END:\n"
      "** ASSISTANT A1\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n"
      "*** USER Branch A\n"
      ":PROPERTIES:\n"
      ":ID: ba\n"
      ":END:\n"
      "*** ASSISTANT Reply A\n"
      ":PROPERTIES:\n"
      ":ID: aa\n"
      ":END:\n"
      "*** USER Branch B\n"
      ":PROPERTIES:\n"
      ":ID: bb\n"
      ":THREAD: new\n"
      ":END:\n"
      "*** ASSISTANT Reply B\n"
      ":PROPERTIES:\n"
      ":ID: ab\n"
      ":END:\n"
      "** Note\n"
      ":PROPERTIES:\n"
      ":ID: raw\n"
      ":END:\n"
      "** USER Q2\n"
      ":PROPERTIES:\n"
      ":ID: q2\n"
      ":END:\n");
  CHECK(BuildThreadPath(doc, "q2") ==
        std::vector<std::string>{"q1", "a1", "q2"});
  CHECK(BuildThreadPath(doc, "aa") ==
        std::vector<std::string>{"q1", "a1", "ba", "aa"});
  CHECK(BuildThreadPath(doc, "ab") ==
        std::vector<std::string>{"q1", "a1", "bb", "ab"});
}

TEST_CASE("TraversePreOrder supports full walk and early stop", "[org][doc]") {
  const OrgDocument doc = MakeBranchDoc();
  std::vector<std::string> visited;
  TraversePreOrder(doc, [&](const OrgNode& n) { visited.push_back(n.id); });
  CHECK(visited == std::vector<std::string>{"r", "a", "t1", "ba", "bb", "note"});

  std::vector<std::string> partial;
  TraversePreOrder(doc, [&](const OrgNode& n) {
    partial.push_back(n.id);
    return n.id != "t1";
  });
  CHECK(partial == std::vector<std::string>{"r", "a", "t1"});
}

TEST_CASE("EscapeOrgExampleBody preserves multi-comma lines on round-trip",
          "[org][escape]") {
  const std::string original =
      "* heading\n"
      ",* already escaped\n"
      ",,* double comma\n"
      ",#+keyword\n"
      ",,#+double keyword\n"
      "plain line";
  const std::string escaped = EscapeOrgExampleBody(original);
  CHECK(escaped.find(",,* already escaped") != std::string::npos);
  CHECK(escaped.find(",,,* double comma") != std::string::npos);
  CHECK(escaped.find(",,,#+double keyword") != std::string::npos);

  const OrgDocument reparsed = ParseOrg(
      "* USER Test\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "** TOOL diff_tool\n"
      ":PROPERTIES:\n"
      ":ID: t1\n"
      ":TOOL_NAME: edit_file\n"
      ":TOOL_STATUS: ok\n"
      ":END:\n"
      "#+begin_src diff :type tool_result\n" +
      escaped +
      "\n#+end_src\n");
  ToolNodeRecord rec;
  REQUIRE(ParseToolNodeBlocks(*reparsed.Find("t1"), rec));
  CHECK(rec.output == original);
}

TEST_CASE("UpsertNodeProperties does not leak synthetic __line_ IDs to disk",
          "[org][mutate]") {
  OrgDocument doc = ParseOrg("* Heading Without Explicit Id\nBody line\n");
  REQUIRE(doc.root_ids.size() == 1);
  const std::string synth_id = doc.root_ids[0];
  REQUIRE(synth_id.starts_with("__line_"));
  REQUIRE(UpsertNodeProperties(doc, synth_id, {{"CUSTOM_KEY", "val"}}));
  CHECK(doc.raw_source.find("__line_") == std::string::npos);
  CHECK(doc.raw_source.find(":CUSTOM_KEY: val") != std::string::npos);
}

TEST_CASE("Parser recovers from unclosed THINKING drawer at next heading",
          "[org][parser]") {
  const OrgDocument doc = ParseOrg(
      "* ASSISTANT Broken\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n"
      ":THINKING:\n"
      "thought line without end\n"
      "* USER Next Turn\n"
      ":PROPERTIES:\n"
      ":ID: u2\n"
      ":END:\n"
      "Still parsed!\n");
  REQUIRE(doc.Find("a1") != nullptr);
  REQUIRE(doc.Find("u2") != nullptr);
  CHECK(doc.Find("a1")->thinking == "thought line without end");
  CHECK(doc.Find("u2")->body == "Still parsed!");
}

TEST_CASE("BuildThreadPath preserves ASSISTANT Raw subheadings that contain USER branches",
          "[org][dialogue]") {
  const OrgDocument doc = ParseOrg(
      "* Topic\n"
      ":PROPERTIES:\n"
      ":ID: top\n"
      ":END:\n"
      "** USER Ask\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Overview please\n"
      "** ASSISTANT Answer\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n"
      "Intro\n"
      "*** 1. Section One\n"
      "Body one\n"
      "**** USER Branch on section 1\n"
      ":PROPERTIES:\n"
      ":ID: b1\n"
      ":END:\n"
      "Tell me more about 1\n"
      "**** ASSISTANT Reply on section 1\n"
      ":PROPERTIES:\n"
      ":ID: ba1\n"
      ":END:\n"
      "Details on 1\n"
      "**** USER Alt branch on section 1\n"
      ":PROPERTIES:\n"
      ":ID: b2\n"
      ":THREAD: new\n"
      ":END:\n"
      "Different angle on 1\n"
      "*** 2. Section Two\n"
      "Body two\n"
      "*** TOOL T1\n"
      ":PROPERTIES:\n"
      ":ID: t1\n"
      ":END:\n");

  const auto* a1 = doc.Find("a1");
  REQUIRE(a1 != nullptr);
  REQUIRE(a1->children.size() == 3);
  const std::string& raw1 = a1->children[0];
  const std::string& raw2 = a1->children[1];

  CHECK(ContextParentId(doc, "b1") == raw1);
  CHECK(ContextParentId(doc, raw1) == "a1");
  CHECK(ContextParentId(doc, "b2") == raw1);

  // Branch b1 sees u1 -> a1 (with both Raw subheadings + T1) -> b1, skipping b2.
  CHECK(BuildThreadPath(doc, "b1") ==
        std::vector<std::string>{"u1", "a1", raw1, raw2, "t1", "b1"});
  // Second branch b2 under the same Raw subheading skips b1 and ba1.
  CHECK(BuildThreadPath(doc, "b2") ==
        std::vector<std::string>{"u1", "a1", raw1, raw2, "t1", "b2"});
  // Reply ba1 sees b1 as its immediate dialogue predecessor.
  CHECK(BuildThreadPath(doc, "ba1") ==
        std::vector<std::string>{"u1", "a1", raw1, raw2, "t1", "b1", "ba1"});
}
