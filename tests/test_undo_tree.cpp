#include <catch2/catch_test_macros.hpp>

#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/component/mouse.hpp"
#include "ftxui-kitty/screen/screen.hpp"
#include "llm/runner.hpp"
#include "org/doc_history.hpp"
#include "org/parser.hpp"
#include "test_temp_dir.hpp"
#include "ui/doc_view_controller.hpp"
#include "ui/llm_bridge.hpp"
#include "ui/undo_tree_pane.hpp"
#include "util/atomic_fs.hpp"
#include "util/codec.hpp"
#include "util/diff.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>
#include <zstd.h>

using namespace orgness;
using namespace orgness::org;
using namespace orgness::ui;

namespace {

std::string ScreenPlainText(const ftxui::Screen& scr) {
  std::string out;
  for (int y = 0; y < scr.dimy(); ++y) {
    for (int x = 0; x < scr.dimx(); ++x) {
      const auto& ch = scr.CellAt(x, y).character;
      out += ch.empty() ? " " : ch;
    }
    out.push_back('\n');
  }
  return out;
}

class BlockingCancelProvider final : public llm::LlmProvider {
 public:
  llm::TurnResult StreamTurn(const llm::ResolvedConfig&,
                             std::string_view,
                             std::string_view,
                             const std::vector<llm::Message>&,
                             const std::vector<llm::ToolSpec>&,
                             const std::function<bool()>& is_cancelled,
                             const std::function<void(const llm::StreamEvent&)>&) override {
    while (!is_cancelled()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    llm::TurnResult res;
    res.stop_reason = llm::StopReason::Cancelled;
    return res;
  }
};

}  // namespace

TEST_CASE("util::TextPatch round-trips byte-exact across edge cases and detects corruption",
          "[util][diff][undo-tree]") {
  const std::vector<std::pair<std::string, std::string>> pairs = {
      {"", ""},
      {"", "hello"},
      {"hello", ""},
      {"no trailing nl", "no trailing nl\n"},
      {"line1\r\nline2\r\nline3", "line1\r\nchanged\r\nline3\r\n"},
      {"Привет мир\nСтрока 2\nСтрока 3\n",
       "Привет мир\nИзменено ✨\nНовая\nСтрока 3\n"},
      {"a\nb\nc\nd\ne\nf\n", "a\nX\nc\nY\nZ\nf\n"},
  };

  for (const auto& [before, after] : pairs) {
    const util::TextPatch p = util::ComputeTextPatch(before, after);
    auto fwd = util::ApplyPatchForward(before, p);
    REQUIRE(fwd.has_value());
    CHECK(*fwd == after);

    auto bwd = util::ApplyPatchBackward(after, p);
    REQUIRE(bwd.has_value());
    CHECK(*bwd == before);
  }

  // Corrupted removed slice must fail closed with std::unexpected.
  const util::TextPatch p = util::ComputeTextPatch("alpha\nbeta\n", "alpha\ngamma\n");
  CHECK_FALSE(util::ApplyPatchForward("alpha\nWRONG\n", p).has_value());
  CHECK_FALSE(util::ApplyPatchBackward("alpha\nWRONG\n", p).has_value());
}

TEST_CASE("DocHistory supports branching, sibling switching, keyframes, registers, and pruning",
          "[org][undo-tree]") {
  DocHistory h(/*max_nodes=*/64, /*max_bytes=*/8 * 1024 * 1024);
  h.Reset("* Root\n", std::nullopt, /*saved_to_disk=*/true, EditKind::Initial,
          "init");
  const UndoNodeId n_root = h.RootId();
  CHECK(h.SavedId() == n_root);

  // Build branch A: root -> a1 -> a2.
  const UndoNodeId a1 =
      h.CommitEdit("* Root\n", std::nullopt, "* A1\n", std::nullopt,
                   EditKind::InlineEdit, "a1");
  const UndoNodeId a2 =
      h.CommitEdit("* A1\n", std::nullopt, "* A2\n", std::nullopt,
                   EditKind::InlineEdit, "a2");
  CHECK(h.CurrentId() == a2);

  // Undo to root and build branch B: root -> b1 -> b2.
  REQUIRE(h.Undo().has_value());
  REQUIRE(h.Undo().has_value());
  CHECK(h.CurrentId() == n_root);
  const UndoNodeId b1 =
      h.CommitEdit("* Root\n", std::nullopt, "* B1\n", std::nullopt,
                   EditKind::InlineEdit, "b1");
  const UndoNodeId b2 =
      h.CommitEdit("* B1\n", std::nullopt, "* B2\n", std::nullopt,
                   EditKind::InlineEdit, "b2");
  CHECK(h.BranchCount() == 2);

  // SwitchSiblingBranch(-1) from b2 jumps directly to a2 at matching depth!
  auto sw_left = h.SwitchSiblingBranch(-1);
  REQUIRE(sw_left.has_value());
  CHECK(sw_left->node_id == a2);
  CHECK(h.CurrentSource() == "* A2\n");

  // SwitchSiblingBranch(+1) from a2 jumps straight back to b2!
  auto sw_right = h.SwitchSiblingBranch(+1);
  REQUIRE(sw_right.has_value());
  CHECK(sw_right->node_id == b2);
  CHECK(h.CurrentSource() == "* B2\n");

  // Standing directly on the fork (n_root), SwitchSiblingBranch switches active
  // outgoing branch before Redo descends into it.
  REQUIRE(h.JumpToNode(n_root).has_value());
  CHECK(h.Find(n_root)->active_branch == 1);  // b1
  auto fork_sw = h.SwitchSiblingBranch(-1);
  REQUIRE(fork_sw.has_value());
  CHECK(fork_sw->node_id == n_root);
  CHECK(h.Find(n_root)->active_branch == 0);  // a1
  auto down = h.Redo();
  REQUIRE(down.has_value());
  CHECK(down->node_id == a1);

  // Registers store, list, jump, and clear cleanly.
  CHECK(h.SetRegister('a', b2));
  CHECK(h.RegisterNode('a') == b2);
  CHECK(h.RegistersForNode(b2) == std::vector<char>{'a'});
  CHECK_FALSE(h.SetRegister('!', b2));

  // Pruning protects root, active path, and saved path; allows inactive branch.
  CHECK(h.PruneBranch(n_root) == PruneBranchResult::ProtectedRoot);
  CHECK(h.PruneBranch(a1) == PruneBranchResult::ProtectedActivePath);
  CHECK(h.PruneBranch(b1) == PruneBranchResult::Ok);
  CHECK(h.Find(b1) == nullptr);
  CHECK(h.Find(b2) == nullptr);
  CHECK_FALSE(h.RegisterNode('a').has_value());

  // Keyframes materialize every kKeyframeInterval hops and reconstruct accurately.
  REQUIRE(h.JumpToNode(a2).has_value());
  std::string cur = "* A2\n";
  std::vector<std::pair<UndoNodeId, std::string>> chain;
  for (int i = 0; i < 36; ++i) {
    std::string next = cur + "line " + std::to_string(i) + "\n";
    UndoNodeId id = h.CommitEdit(cur, std::nullopt, next, std::nullopt,
                                 EditKind::InlineEdit, "step");
    chain.emplace_back(id, next);
    cur = std::move(next);
  }
  size_t keyframes = 0;
  for (const auto& [id, node] : h.Nodes()) {
    (void)id;
    if (node.keyframe_source.has_value()) {
      ++keyframes;
    }
  }
  CHECK(keyframes >= 3);
  for (const auto& [id, expected_text] : chain) {
    auto rec = h.ReconstructSource(id);
    REQUIRE(rec.has_value());
    CHECK(*rec == expected_text);
  }
}

TEST_CASE("DocHistory XDG persistence enforces 0600/0700 perms and handles unsaved/external edits",
          "[org][undo-tree][persistence]") {
  test::ScopedTempDir tmp("undo_tree_io");
  const auto org_path = tmp.path / "session.org";
  const auto state_dir = tmp.path / "state";
  const auto hist_path = DocHistory::UndoTreeFilePathFor(org_path, state_dir);

  DocHistory h;
  h.Reset("* V1\n", std::nullopt, /*saved_to_disk=*/true, EditKind::Initial);
  const UndoNodeId v2 =
      h.CommitEdit("* V1\n", std::nullopt, "* V2\n", std::nullopt,
                   EditKind::InlineEdit, "v2");
  h.MarkSaved("* V2\n");
  CHECK(h.SavedId() == v2);
  const UndoNodeId v3_unsaved =
      h.CommitEdit("* V2\n", std::nullopt, "* V3 unsaved\n", std::nullopt,
                   EditKind::InlineEdit, "v3");
  REQUIRE(h.SetRegister('k', v3_unsaved));

  auto saved = h.SaveToFile(hist_path, org_path);
  REQUIRE(saved.has_value());

  // Verify 0700 dir and 0600 file permissions.
  struct stat dir_st{};
  REQUIRE(::stat(state_dir.c_str(), &dir_st) == 0);
  CHECK((dir_st.st_mode & 0777) == 0700);
  struct stat file_st{};
  REQUIRE(::stat(hist_path.c_str(), &file_st) == 0);
  CHECK((file_st.st_mode & 0777) == 0600);

  // 1. Exact reload when disk matches current_id.
  {
    DocHistory reloaded;
    auto out = reloaded.LoadFromFile(hist_path, "* V3 unsaved\n");
    REQUIRE(out.has_value());
    CHECK(*out == UndoLoadOutcome::LoadedExact);
    CHECK(reloaded.CurrentId() == v3_unsaved);
    CHECK(reloaded.RegisterNode('k') == v3_unsaved);
  }

  // 2. Reload when disk matches saved_id (v2): lands on v2 while PRESERVING v3_unsaved!
  {
    DocHistory reloaded;
    auto out = reloaded.LoadFromFile(hist_path, "* V2\n");
    REQUIRE(out.has_value());
    CHECK(*out == UndoLoadOutcome::LoadedSavedWithUnsavedBranch);
    CHECK(reloaded.CurrentId() == v2);
    CHECK(reloaded.CurrentSource() == "* V2\n");
    auto redone = reloaded.Redo();
    REQUIRE(redone.has_value());
    CHECK(redone->node_id == v3_unsaved);
    CHECK(redone->raw_source == "* V3 unsaved\n");
  }

  // 3. Reload after external modification attaches "external edit" child under saved_id.
  {
    DocHistory reloaded;
    auto out = reloaded.LoadFromFile(hist_path, "* V2 edited in emacs\n");
    REQUIRE(out.has_value());
    CHECK(*out == UndoLoadOutcome::LoadedWithExternalEdit);
    CHECK(reloaded.CurrentSource() == "* V2 edited in emacs\n");
    const auto* cur = reloaded.Find(reloaded.CurrentId());
    REQUIRE(cur != nullptr);
    CHECK(cur->kind == EditKind::ExternalDisk);
    CHECK(cur->parent_id == v2);
    CHECK(reloaded.SavedId() == cur->id);
    // Old unsaved branch v3_unsaved is STILL reachable via sibling branch switch!
    auto sw = reloaded.SwitchSiblingBranch(-1);
    REQUIRE(sw.has_value());
    CHECK(sw->node_id == v3_unsaved);
  }

  // 4. Corrupt JSON fails cleanly.
  {
    std::ofstream bad(hist_path, std::ios::binary | std::ios::trunc);
    bad << "{not valid json";
    bad.close();
    DocHistory reloaded;
    CHECK_FALSE(reloaded.LoadFromFile(hist_path, "* V2\n").has_value());
  }
}

TEST_CASE("UndoTreePane renders top-down graph, live-previews, toggles diff/timestamps/registers, and rolls back on Esc",
          "[ui][undo-tree]") {
  const std::string v0 =
      "* USER First\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "alpha\n";
  OrgDocument doc = ParseOrg(v0);
  ViewerOptions opts;
  opts.display_name = "ut.org";
  DocViewHost dv_host;
  dv_host.content_width = [] { return 60; };
  dv_host.pane_rows = [] { return 24; };
  dv_host.is_focused = [] { return true; };
  DocViewController dv(doc, opts, std::move(dv_host));
  dv.LoadIntoView(false, {});

  // Create branch A (rename u1 -> BranchA) then undo and create branch B (rename u1 -> BranchB).
  {
    auto before = dv.CaptureDocSnapshot();
    REQUIRE(org::RenameNode(dv.Doc(), "u1", "BranchA"));
    dv.RecordEdit(std::move(before), EditKind::Rename, "BranchA");
    dv.LoadIntoView(false, {});
  }
  REQUIRE(dv.Undo(/*blocked_by_llm=*/false));
  CHECK(dv.Doc().Find("u1")->title == "First");
  {
    auto before = dv.CaptureDocSnapshot();
    REQUIRE(org::RenameNode(dv.Doc(), "u1", "BranchB"));
    dv.RecordEdit(std::move(before), EditKind::Rename, "BranchB");
    dv.LoadIntoView(false, {});
  }
  CHECK(dv.History().BranchCount() == 2);

  bool closed_restore_edit = false;
  std::string last_note;
  UndoTreePane pane(UndoTreePaneHost{
      .history = [&]() -> DocHistory& { return dv.History(); },
      .lang = [] { return Lang::En; },
      .tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); },
      .on_preview_node = [&](UndoNodeId id) { dv.PreviewHistoryNode(id); },
      .on_restore_entry = [&](DocSnapshot s) { dv.RestoreDocSnapshot(std::move(s)); },
      .set_note = [&](std::string s) { last_note = std::move(s); },
      .on_closed = [&](bool re) { closed_restore_edit = re; },
  });

  pane.Open(dv.CaptureDocSnapshot(), /*restore_edit_mode=*/true);
  REQUIRE(pane.IsOpen());
  CHECK_FALSE(pane.DiffOpen());  // Diff collapsed by default.
  CHECK_FALSE(pane.ShowTimestamps());

  auto render_pane = [&]() {
    auto scr = ftxui::Screen::Create(ftxui::Dimension::Fixed(44),
                                     ftxui::Dimension::Fixed(24));
    ftxui::Render(scr, pane.Render(44, 24));
    return ScreenPlainText(scr);
  };

  const std::string initial_txt = render_pane();
  CHECK(initial_txt.find("Undo Tree") != std::string::npos);
  CHECK(initial_txt.find("BranchB") != std::string::npos);
  CHECK(initial_txt.find("BranchA") != std::string::npos);
  // Top-down axis: root ("init") must appear strictly ABOVE "BranchB".
  CHECK(initial_txt.find("init") < initial_txt.find("BranchB"));

  // ← switches to sibling BranchA with live preview on DocViewController!
  REQUIRE(pane.OnEvent(ftxui::Event::ArrowLeft, 44, 24));
  CHECK(dv.Doc().Find("u1")->title == "BranchA");

  // Store register 'a' on BranchA, jump to saved ★ (root), then jump back via 'r' + 'a'.
  REQUIRE(pane.OnEvent(ftxui::Event::Character('m'), 44, 24));
  REQUIRE(pane.OnEvent(ftxui::Event::Character('a'), 44, 24));
  REQUIRE(pane.OnEvent(ftxui::Event::Character('s'), 44, 24));
  CHECK(dv.Doc().Find("u1")->title == "First");
  REQUIRE(pane.OnEvent(ftxui::Event::Character('r'), 44, 24));
  REQUIRE(pane.OnEvent(ftxui::Event::Character('a'), 44, 24));
  CHECK(dv.Doc().Find("u1")->title == "BranchA");

  // Toggle diff (d), cycle mode (D), toggle timestamps (t).
  REQUIRE(pane.OnEvent(ftxui::Event::Character('d'), 44, 24));
  CHECK(pane.DiffOpen());
  CHECK(pane.DiffMode() == UndoDiffMode::VsParent);
  const std::string diff_txt = render_pane();
  CHECK(diff_txt.find("diff: vs parent") != std::string::npos);
  CHECK(diff_txt.find("BranchA") != std::string::npos);

  REQUIRE(pane.OnEvent(ftxui::Event::Character('D'), 44, 24));
  CHECK(pane.DiffMode() == UndoDiffMode::VsEntry);
  REQUIRE(pane.OnEvent(ftxui::Event::Character('D'), 44, 24));
  CHECK(pane.DiffMode() == UndoDiffMode::VsSaved);
  REQUIRE(pane.OnEvent(ftxui::Event::Character('t'), 44, 24));
  CHECK(pane.ShowTimestamps());

  // Esc aborts and rolls back completely to BranchB + restores EditMode flag!
  REQUIRE(pane.OnEvent(ftxui::Event::Escape, 44, 24));
  CHECK_FALSE(pane.IsOpen());
  CHECK(closed_restore_edit);
  CHECK(dv.Doc().Find("u1")->title == "BranchB");

  // Reopen: diff_open & show_timestamps preferences remembered for the session.
  pane.Open(dv.CaptureDocSnapshot(), /*restore_edit_mode=*/false);
  CHECK(pane.DiffOpen());
  CHECK(pane.ShowTimestamps());
  // Switch to BranchA and commit with Enter.
  REQUIRE(pane.OnEvent(ftxui::Event::ArrowLeft, 44, 24));
  REQUIRE(pane.OnEvent(ftxui::Event::Return, 44, 24));
  CHECK_FALSE(pane.IsOpen());
  CHECK_FALSE(closed_restore_edit);
  CHECK(dv.Doc().Find("u1")->title == "BranchA");
}

TEST_CASE("RunManager::CancelOnlyActive cancels sole run tree from any branch and rejects ambiguous multi-runs",
          "[llm][cancel]") {
  test::ScopedTempDir tmp("cancel_only_active");
  const auto session_path = tmp.path / "s.org";
  const std::string src =
      "* USER U1\n:PROPERTIES:\n:ID: u1\n:END:\nhi\n\n"
      "** ASSISTANT ...\n:PROPERTIES:\n:ID: a1\n:STATUS: running\n:END:\n\n"
      "* USER U2\n:PROPERTIES:\n:ID: u2\n:END:\nbye\n\n"
      "** ASSISTANT ...\n:PROPERTIES:\n:ID: a2\n:STATUS: running\n:END:\n";
  OrgDocument doc = ParseOrg(src);

  llm::RunManager mgr(
      [] {},
      [](llm::WireProtocol) {
        return std::make_unique<BlockingCancelProvider>();
      });

  auto make_req = [&](std::string aid, std::string tid, std::string parent_run) {
    llm::RunRequest req;
    req.assistant_node_id = std::move(aid);
    req.target_node_id = std::move(tid);
    req.parent_run_id = std::move(parent_run);
    req.config.provider_name = "mock";
    req.config.model = "mock-1";
    req.config.read_api_key_command = "echo key";
    req.context.messages.push_back(
        llm::Message{llm::Role::User, "hello", {}, {}, {}, {}, false});
    req.doc_snapshot = std::make_shared<OrgDocument>(doc);
    req.session_path = session_path;
    req.workspace_dir = tmp.path;
    req.generate_title = false;
    return req;
  };

  // 1. Two independent active runs -> CancelOnlyActive() returns false!
  REQUIRE(mgr.StartRun(make_req("a1", "u1", "")));
  REQUIRE(mgr.StartRun(make_req("a2", "u2", "")));
  CHECK(mgr.ActiveCount() == 2);
  CHECK_FALSE(mgr.CancelOnlyActive());

  // Cancel a2 explicitly and drain until only a1 remains.
  REQUIRE(mgr.Cancel("a2"));
  const auto deadline1 =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (mgr.IsRunning("a2") && std::chrono::steady_clock::now() < deadline1) {
    (void)mgr.DrainUpdates();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  REQUIRE_FALSE(mgr.IsRunning("a2"));
  REQUIRE(mgr.ActiveCount() == 1);

  // 2. Sole active run tree (a1 + child subagent s1) -> CancelOnlyActive() cancels both!
  REQUIRE(mgr.StartRun(make_req("s1", "u1", "a1")));
  CHECK(mgr.ActiveCount() == 2);
  CHECK(mgr.CancelOnlyActive());

  const auto deadline2 =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (mgr.ActiveCount() > 0 && std::chrono::steady_clock::now() < deadline2) {
    (void)mgr.DrainUpdates();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(mgr.ActiveCount() == 0);
  mgr.CancelAllAndJoin();
}

TEST_CASE("util::codec Base64 + Zstd round-trips and enforces decompression limits",
          "[util][codec][undo-tree]") {
  for (std::string_view sample :
       {"", "a", "ab", "abc", "Hello, Org-mode! Привет ✨\n",
        "0123456789abcdef"}) {
    const std::string enc = util::Base64Encode(sample);
    auto dec = util::Base64Decode(enc);
    REQUIRE(dec.has_value());
    CHECK(*dec == sample);
  }
  // Decoder ignores line-wrapping whitespace and rejects malformed input.
  auto wrapped = util::Base64Decode("SGVs\nbG8g\r\n V29y bGQ=");
  REQUIRE(wrapped.has_value());
  CHECK(*wrapped == "Hello World");
  CHECK_FALSE(util::Base64Decode("!!!").has_value());
  CHECK_FALSE(util::Base64Decode("abc").has_value());

  // Zstd compresses repetitive JSON strongly and enforces max_output_bytes.
  std::string big;
  for (int i = 0; i < 400; ++i) {
    big += R"({"id":1,"kind":"inline_edit","label":"edit line )";
    big += std::to_string(i) + "\"}\n";
  }
  auto comp = util::ZstdCompress(big);
  REQUIRE(comp.has_value());
  CHECK(comp->size() * 4 < big.size());
  auto decomp = util::ZstdDecompress(*comp);
  REQUIRE(decomp.has_value());
  CHECK(*decomp == big);
  // Zip-bomb guard: reject when max_output_bytes is smaller than frame size.
  CHECK_FALSE(util::ZstdDecompress(*comp, 256).has_value());
  CHECK_FALSE(util::ZstdDecompress("not-a-zstd-frame").has_value());
}

TEST_CASE("Embedded :ORGNESS_UNDO_TREE: drawer round-trips byte-exact, survives rename, and stays read-only",
          "[org][ui][undo-tree][embedded]") {
  // 1. Byte-exact round-trip across all preamble/heading shapes.
  const std::string b64 = util::Base64Encode(std::string(120, 'Z'));
  const std::vector<std::string> shapes = {
      "",
      "no trailing newline",
      "#+TITLE: Only Preamble\n",
      "* USER No Preamble\nbody\n",
      "#+TITLE: Session\n#+CWD: /tmp\n\n* SYSTEM Sys\nbody\n",
      "#+TITLE: Tight\n* USER Tight Heading\nbody\n",
  };
  for (const auto& clean : shapes) {
    const std::string embedded = EmbedUndoTreeDrawer(clean, b64);
    CHECK(embedded.find(":ORGNESS_UNDO_TREE:\nv1 zstd+base64\n") !=
          std::string::npos);
    CHECK(embedded.find("\n:END:") != std::string::npos);
    const auto ex = ExtractUndoTreeDrawer(embedded);
    REQUIRE(ex.found);
    CHECK(ex.clean_source == clean);
    CHECK(ex.base64_payload == b64);
    // Embedding again is idempotent.
    CHECK(EmbedUndoTreeDrawer(embedded, b64) == embedded);
  }

  // Literal :ORGNESS_UNDO_TREE: inside a message body after a heading is NOT stripped.
  const std::string body_mention =
      "* USER Ask\n"
      ":ORGNESS_UNDO_TREE:\n"
      "v1 zstd+base64\n"
      "AAAA\n"
      ":END:\n";
  const auto ex_body = ExtractUndoTreeDrawer(body_mention);
  CHECK_FALSE(ex_body.found);
  CHECK(ex_body.clean_source == body_mention);

  // 2. End-to-end save into .org file, rename file, reload, verify branches,
  // clean preamble/source, subsequent save without false conflict, and external edit.
  test::ScopedTempDir tmp("undo_embedded");
  const auto path1 = tmp.path / "orig.org";
  const std::string initial_org =
      "#+TITLE: Demo\n"
      "#+CWD: /tmp\n\n"
      "* USER First\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "hello\n";
  REQUIRE(util::WriteFileAtomic(path1, initial_org).has_value());

  {
    auto parsed = ParseOrgFile(path1);
    REQUIRE(parsed.document.has_value());
    OrgDocument doc = std::move(*parsed.document);
    ViewerOptions opts;
    opts.file_path = path1;
    opts.display_name = "orig.org";
    DocViewController dv(doc, opts, {
        .content_width = [] { return 80; },
        .pane_rows = [] { return 24; },
        .is_focused = [] { return true; },
    });
    dv.LoadIntoView(false, {});
    dv.LoadPersistentUndoTree();

    // Branch A then undo then Branch B + register 'r'.
    auto b1 = dv.CaptureDocSnapshot();
    REQUIRE(RenameNode(dv.Doc(), "u1", "BranchA"));
    dv.RecordEdit(std::move(b1), EditKind::Rename, "BranchA");
    REQUIRE(dv.Undo(false));
    auto b2 = dv.CaptureDocSnapshot();
    REQUIRE(RenameNode(dv.Doc(), "u1", "BranchB"));
    dv.RecordEdit(std::move(b2), EditKind::Rename, "BranchB");
    REQUIRE(dv.History().SetRegister('r', dv.History().CurrentId()));
    dv.LoadIntoView(false, {});

    REQUIRE(dv.SaveDocument(/*force=*/false));
    CHECK_FALSE(dv.Dirty());
    CHECK_FALSE(dv.ExternalConflict());

    // Second save right after must not trigger a false ExternalConflict.
    auto b3 = dv.CaptureDocSnapshot();
    REQUIRE(RenameNode(dv.Doc(), "u1", "BranchB2"));
    dv.RecordEdit(std::move(b3), EditKind::Rename, "BranchB2");
    REQUIRE(dv.SaveDocument(/*force=*/false));
    CHECK_FALSE(dv.ExternalConflict());
  }

  // Verify the on-disk .org file literally contains the folded preamble drawer.
  auto raw_on_disk = util::ReadFileAll(path1);
  REQUIRE(raw_on_disk.has_value());
  CHECK(raw_on_disk->find(":ORGNESS_UNDO_TREE:\nv1 zstd+base64\n") !=
        std::string::npos);
  CHECK(raw_on_disk->find(":ORGNESS_UNDO_TREE:") <
        raw_on_disk->find("* USER BranchB2"));

  // Rename file to a completely different path — undo-tree moves WITH the file!
  const auto path2 = tmp.path / "moved_copy.org";
  std::filesystem::rename(path1, path2);

  {
    auto parsed = ParseOrgFile(path2);
    REQUIRE(parsed.document.has_value());
    OrgDocument doc = std::move(*parsed.document);
    // Clean document has ZERO base64 drawer leakage in raw_source or preamble.
    CHECK(doc.raw_source.find(":ORGNESS_UNDO_TREE:") == std::string::npos);
    CHECK_FALSE(doc.embedded_undo_tree_blob.empty());
    CHECK(GetDocumentPreamble(doc).find(":ORGNESS_UNDO_TREE:") ==
          std::string::npos);

    ViewerOptions opts;
    opts.file_path = path2;
    opts.display_name = "moved_copy.org";
    DocViewController dv(doc, opts, {
        .content_width = [] { return 80; },
        .pane_rows = [] { return 24; },
        .is_focused = [] { return true; },
    });
    dv.LoadIntoView(false, {});
    dv.LoadPersistentUndoTree();

    CHECK(dv.History().BranchCount() == 2);
    CHECK(dv.History().SavedId() == dv.History().CurrentId());
    CHECK(dv.History().RegisterNode('r').has_value());

    // Switch back to BranchA directly from the moved file's embedded drawer!
    auto sw = dv.History().SwitchSiblingBranch(-1);
    REQUIRE(sw.has_value());
    CHECK(sw->raw_source.find("* USER BranchA") != std::string::npos);
    // Save again on moved file succeeds with zero false conflict.
    REQUIRE(dv.SaveDocument(/*force=*/false));
    CHECK_FALSE(dv.ExternalConflict());
  }

  // 3. External edit to the clean body (leaving drawer intact) attaches external edit.
  {
    auto disk_now = util::ReadFileAll(path2);
    REQUIRE(disk_now.has_value());
    const size_t pos = disk_now->find("hello\n");
    REQUIRE(pos != std::string::npos);
    disk_now->replace(pos, 6, "edited externally\n");
    REQUIRE(util::WriteFileAtomic(path2, *disk_now).has_value());

    auto parsed = ParseOrgFile(path2);
    REQUIRE(parsed.document.has_value());
    OrgDocument doc = std::move(*parsed.document);
    ViewerOptions opts;
    opts.file_path = path2;
    DocViewController dv(doc, opts, {
        .content_width = [] { return 80; },
        .pane_rows = [] { return 24; },
        .is_focused = [] { return true; },
    });
    dv.LoadIntoView(false, {});
    dv.LoadPersistentUndoTree();
    const auto* cur = dv.History().Find(dv.History().CurrentId());
    REQUIRE(cur != nullptr);
    CHECK(cur->kind == EditKind::ExternalDisk);
    CHECK(dv.History().BranchCount() >= 2);
  }
}

TEST_CASE("Review critical fixes: ZstdDecompress streaming/truncated, LoadFromJson malformed/non-UTF-8/UINT64_MAX, drawer edge cases, and SetNodeRawSubtreeBody",
          "[undo][codec][security][regression]") {
  // 1. Streaming zstd frame (ZSTD_CONTENTSIZE_UNKNOWN) > 16 KiB decompresses
  // completely without truncating at 16 KiB, and truncated frames fail cleanly.
  {
    const std::string payload(64 * 1024, 'A');
    ZSTD_CCtx* cctx = ZSTD_createCCtx();
    REQUIRE(cctx != nullptr);
    REQUIRE_FALSE(
        ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, 0)));
    std::string stream_comp(ZSTD_compressBound(payload.size()) + 64, '\0');
    ZSTD_inBuffer in_b{payload.data(), payload.size(), 0};
    ZSTD_outBuffer out_b{stream_comp.data(), stream_comp.size(), 0};
    // Compress via ZSTD_compressStream2 without declaring pledgedSrcSize ->
    // emits a ZSTD_CONTENTSIZE_UNKNOWN streaming frame.
    const size_t rc =
        ZSTD_compressStream2(cctx, &out_b, &in_b, ZSTD_e_end);
    ZSTD_freeCCtx(cctx);
    REQUIRE_FALSE(ZSTD_isError(rc));
    REQUIRE(rc == 0);
    stream_comp.resize(out_b.pos);
    CHECK(ZSTD_getFrameContentSize(stream_comp.data(), stream_comp.size()) ==
          ZSTD_CONTENTSIZE_UNKNOWN);

    const auto dec = util::ZstdDecompress(stream_comp, 1024 * 1024);
    REQUIRE(dec.has_value());
    CHECK(*dec == payload);

    // Truncated stream frame must be rejected, not silently accepted.
    const auto trunc = util::ZstdDecompress(
        std::string_view(stream_comp).substr(0, stream_comp.size() / 2),
        1024 * 1024);
    CHECK_FALSE(trunc.has_value());
  }

  // 2. DocHistory::LoadFromCompressedBase64 rejects wrong JSON types, negative
  // unsigneds, and UINT64_MAX ids cleanly via std::unexpected without throwing.
  {
    auto wrap_json = [](std::string_view j) {
      const auto comp = util::ZstdCompress(j);
      REQUIRE(comp.has_value());
      return util::Base64Encode(*comp);
    };
    DocHistory h;
    CHECK_FALSE(
        h.LoadFromCompressedBase64(wrap_json(R"({"version":"1","nodes":[]})"), "")
            .has_value());
    CHECK_FALSE(
        h.LoadFromCompressedBase64(
             wrap_json(R"({"version":1,"root_id":"bad","nodes":[{"id":1}]})"),
             "")
            .has_value());
    CHECK_FALSE(
        h.LoadFromCompressedBase64(
             wrap_json(R"({"version":1,"root_id":1,"nodes":[{"id":null}]})"),
             "")
            .has_value());
    CHECK_FALSE(
        h.LoadFromCompressedBase64(
             wrap_json(
                 R"({"version":1,"root_id":1,"nodes":[{"id":18446744073709551615,"keyframe_source":"x"}]})"),
             "x")
            .has_value());
    CHECK_FALSE(
        h.LoadFromCompressedBase64(
             wrap_json(
                 R"({"version":1,"root_id":1,"nodes":[{"id":1,"keyframe_source":"a","children":[2]},{"id":2,"parent_id":1,"patch_from_parent":{"hunks":[{"old_offset":-1,"new_offset":0,"removed":"","inserted":"b"}]}}]})"),
             "b")
            .has_value());
  }

  // 3. Non-UTF-8 bytes in document/history round-trip losslessly via $b64 JSON
  // encoding instead of throwing nlohmann::json::type_error.316 and wiping history.
  {
    const std::string raw1 = "* USER First\nbyte \xff\xfe ok\n";
    const std::string raw2 = "* USER Second\nbyte \x80\xfe updated\n";
    DocHistory h;
    h.Reset(raw1, std::nullopt, true);
    h.CommitEdit(raw1, std::nullopt, raw2, std::nullopt, EditKind::InlineEdit,
                 "non-utf8 \xff");
    const auto b64 = h.SaveToCompressedBase64("/tmp/nonutf8.org", h.CurrentId());
    REQUIRE(b64.has_value());

    DocHistory loaded;
    const auto out = loaded.LoadFromCompressedBase64(*b64, raw2);
    REQUIRE(out.has_value());
    CHECK(*out == UndoLoadOutcome::LoadedExact);
    const auto prev = loaded.Undo();
    REQUIRE(prev.has_value());
    CHECK(prev->raw_source == raw1);
  }

  // 4. ExtractUndoTreeDrawer handles 7-char #+END_A, *<TAB>, CRLF, duplicates.
  {
    const std::string drawer =
        ":ORGNESS_UNDO_TREE:\nv1 zstd+base64\nYWJj\n:END:";
    const std::string doc =
        "#+BEGIN_A\n* not heading\n#+END_A\n"
        "*\tstill preamble\n" +
        drawer + "\n" + drawer + "\n* Real heading\nbody\n";
    const auto ex = ExtractUndoTreeDrawer(doc);
    CHECK(ex.found);
    CHECK(ex.base64_payload == "YWJj");
    CHECK(ex.clean_source.find(":ORGNESS_UNDO_TREE:") == std::string::npos);
    CHECK(ex.clean_source.find("* Real heading") != std::string::npos);

    // CRLF blank-line preservation.
    const std::string crlf_clean = "#+TITLE: Win\r\n\r\n* Heading\r\nbody\r\n";
    const std::string crlf_emb = EmbedUndoTreeDrawer(crlf_clean, "YWJj");
    const auto crlf_ex = ExtractUndoTreeDrawer(crlf_emb);
    CHECK(crlf_ex.found);
    CHECK(crlf_ex.base64_payload == "YWJj");
    CHECK(crlf_ex.clean_source == crlf_clean);
  }

  // 5. SetNodeRawSubtreeBody never drops text when a drawer contains an
  // unclosed #+begin_src before a level-1 heading.
  {
    OrgDocument doc = ParseOrg(
        "* USER Root\n"
        ":PROPERTIES:\n"
        ":ID: u1\n"
        ":END:\n"
        "initial\n");
    const std::string tricky_body =
        ":THINKING:\n"
        "#+begin_src\n"
        ":END:\n"
        "* Important section\n"
        "Critical user data\n";
    REQUIRE(SetNodeRawSubtreeBody(doc, "u1", 0, tricky_body));
    CHECK(doc.raw_source.find("Important section") != std::string::npos);
    CHECK(doc.raw_source.find("Critical user data") != std::string::npos);
    const OrgDocument reparsed = ParseOrg(doc.raw_source);
    CHECK(reparsed.root_ids.size() == 1);
  }

  // 6. SavePersistentUndoTree persists register/branch changes and cleans up
  // migrated legacy XDG files so they never resurrect.
  {
    test::ScopedTempDir tmp("undo_persist_clean");
    const auto org_path = tmp.path / "session.org";
    const std::string src =
        "* USER Base\n"
        ":PROPERTIES:\n"
        ":ID: u1\n"
        ":END:\n"
        "hello\n";
    REQUIRE(util::WriteFileAtomic(org_path, src).has_value());

    auto parsed = ParseOrgFile(org_path);
    REQUIRE(parsed.document.has_value());
    OrgDocument doc = std::move(*parsed.document);
    ViewerOptions opts;
    opts.file_path = org_path;
    DocViewController dv(doc, opts, {
        .content_width = [] { return 80; },
        .pane_rows = [] { return 24; },
        .is_focused = [] { return true; },
    });
    dv.LoadIntoView(false, {});
    dv.LoadPersistentUndoTree();

    // Edit then undo back to clean disk state, set a register, and call
    // SavePersistentUndoTree() (simulating exit when dirty == false).
    auto b1 = dv.CaptureDocSnapshot();
    REQUIRE(RenameNode(dv.Doc(), "u1", "Edited"));
    dv.RecordEdit(std::move(b1), EditKind::Rename, "Edited");
    REQUIRE(dv.Undo(false));
    REQUIRE(dv.History().SetRegister('k', dv.History().CurrentId()));
    dv.MarkHistoryDirty();
    dv.SyncDirtyWithDisk();
    CHECK_FALSE(dv.Dirty());
    dv.SavePersistentUndoTree();

    auto reloaded = ParseOrgFile(org_path);
    REQUIRE(reloaded.document.has_value());
    CHECK_FALSE(reloaded.document->embedded_undo_tree_blob.empty());
    DocHistory h2;
    const auto out = h2.LoadFromCompressedBase64(
        reloaded.document->embedded_undo_tree_blob,
        reloaded.document->raw_source);
    REQUIRE(out.has_value());
    CHECK(h2.NodeCount() == 2);
    CHECK(h2.RegisterNode('k').has_value());
  }
}

TEST_CASE("Review Wave 2 Undo: PruneToLimits Phase 3 cap enforcement and ID-based UndoNavigationState",
          "[undo][regression]") {
  using namespace orgness::org;

  // 1. PruneToLimits enforces max_nodes even when saved_id_ sits on a sibling
  // branch (Phase 3 drops non-current branches and compacts root toward current).
  {
    DocHistory h(/*max_nodes=*/4, /*max_bytes=*/1024 * 1024);
    h.Reset("v0", std::nullopt, true);
    const UndoNodeId root = h.CurrentId();
    // Saved branch A (2 nodes)
    h.CommitEdit("v0", std::nullopt, "a1", std::nullopt, EditKind::InlineEdit);
    h.MarkSaved("a1");
    // Switch back to root and make 6 edits on branch B -> total > max_nodes (4)
    REQUIRE(h.JumpToNode(root).has_value());
    std::string prev = "v0";
    for (int i = 1; i <= 6; ++i) {
      std::string next = "b" + std::to_string(i);
      h.CommitEdit(prev, std::nullopt, next, std::nullopt, EditKind::InlineEdit);
      prev = next;
    }
    CHECK(h.NodeCount() <= 4);
    CHECK(h.CurrentSource() == "b6");
  }

  // 2. UndoNavigationState stores active child node IDs so pruning sibling 0
  // before RestoreNavigationState keeps sibling 1 selected instead of shifting.
  {
    DocHistory h;
    h.Reset("root", std::nullopt, true);
    const UndoNodeId root = h.CurrentId();
    const UndoNodeId c0 =
        h.CommitEdit("root", std::nullopt, "branch0", std::nullopt,
                     EditKind::InlineEdit);
    REQUIRE(h.JumpToNode(root).has_value());
    const UndoNodeId c1 =
        h.CommitEdit("root", std::nullopt, "branch1", std::nullopt,
                     EditKind::InlineEdit);
    REQUIRE(h.JumpToNode(root).has_value());
    const UndoNodeId c2 =
        h.CommitEdit("root", std::nullopt, "branch2", std::nullopt,
                     EditKind::InlineEdit);
    // Select c1 as active branch and snapshot state.
    REQUIRE(h.JumpToNode(c1).has_value());
    const UndoNavigationState nav = h.SnapshotNavigationState();
    // Prune c0 (preceding sibling index 0), then restore nav state.
    CHECK(h.PruneBranch(c0) == PruneBranchResult::Ok);
    REQUIRE(h.RestoreNavigationState(nav));
    const UndoNode* rnode = h.Find(root);
    REQUIRE(rnode != nullptr);
    REQUIRE(rnode->active_branch < rnode->children.size());
    CHECK(rnode->children[rnode->active_branch] == c1);
    CHECK(c2 != c1);
  }
}
