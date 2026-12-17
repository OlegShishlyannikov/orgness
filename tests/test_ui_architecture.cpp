#include <catch2/catch_test_macros.hpp>

#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/component/mouse.hpp"
#include "ftxui-kitty/dom/elements.hpp"
#include "ftxui-kitty/screen/screen.hpp"
#include "llm/context.hpp"
#include "org/dialogue.hpp"
#include "org/parser.hpp"
#include "test_temp_dir.hpp"
#include "ui/background_timers.hpp"
#include "ui/doc_view_controller.hpp"
#include "ui/editor_controller.hpp"
#include "ui/ftxui_factories.hpp"
#include "ui/llm_bridge.hpp"
#include "ui/modal.hpp"
#include "ui/modals/approval_question_modals.hpp"
#include "ui/modals/confirm_modals.hpp"
#include "ui/modals/schedule_modal.hpp"
#include "ui/platform_io.hpp"
#include "ui/viewer_app.hpp"
#include "util/atomic_fs.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace orgness::ui;

namespace {

std::string RenderToString(ftxui::Element elem, int w = 60, int h = 14) {
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(w),
                                      ftxui::Dimension::Fixed(h));
  ftxui::Render(screen, elem);
  return screen.ToString();
}

class StubModal final : public IModal {
 public:
  StubModal(std::string id,
            ModalFlags flags,
            std::vector<std::string>* log)
      : id_(std::move(id)), flags_(flags), log_(log) {}

  std::string_view Id() const noexcept override { return id_; }
  ModalFlags Flags() const noexcept override { return flags_; }
  bool IsOpen() const noexcept override { return open_; }
  void Close() override {
    if (open_) {
      open_ = false;
      if (log_) log_->push_back("close:" + id_);
    }
  }

  ftxui::Element Render(ftxui::Element bg, int, int) override {
    if (log_) log_->push_back("render:" + id_);
    return ftxui::dbox({std::move(bg), ftxui::text(id_)});
  }

  bool OnEvent(ftxui::Event ev) override {
    if (ev == ftxui::Event::Custom) return false;
    if (log_) log_->push_back("event:" + id_);
    if (ev == ftxui::Event::Escape) {
      Close();
    }
    return true;
  }

 private:
  std::string id_;
  ModalFlags flags_;
  std::vector<std::string>* log_;
  bool open_ = true;
};

}  // namespace

TEST_CASE("ModalStack enforces LIFO Z-order and automatic media pause/resume",
          "[ui][modal]") {
  std::vector<bool> pause_events;
  std::vector<std::string> log;
  ModalStack stack([&](bool paused) { pause_events.push_back(paused); });

  CHECK(stack.Empty());
  CHECK_FALSE(stack.ShouldPauseMedia());
  CHECK_FALSE(stack.BlocksBackgroundDrains());

  stack.Push(std::make_unique<StubModal>("first", ModalFlags::PausesMedia, &log));
  REQUIRE(pause_events == std::vector<bool>{true});
  CHECK(stack.Size() == 1);
  CHECK(stack.Top()->Id() == "first");
  CHECK_FALSE(stack.BlocksBackgroundDrains());

  stack.Push(std::make_unique<StubModal>(
      "second", ModalFlags::PausesMedia | ModalFlags::BlocksBackgroundDrains,
      &log));
  CHECK(pause_events == std::vector<bool>{true});  // no redundant callback
  CHECK(stack.Size() == 2);
  CHECK(stack.Top()->Id() == "second");
  CHECK(stack.BlocksBackgroundDrains());

  // Render overlays bottom-to-top, OnEvent dispatches top-first.
  log.clear();
  (void)stack.Render(ftxui::text("bg"), 40, 10);
  CHECK(log == std::vector<std::string>{"render:first", "render:second"});

  log.clear();
  CHECK(stack.OnEvent(ftxui::Event::Character('x')));
  CHECK(log == std::vector<std::string>{"event:second"});

  // Escape closes top modal only; media stays paused while "first" remains.
  CHECK(stack.OnEvent(ftxui::Event::Escape));
  CHECK(stack.Size() == 1);
  CHECK(stack.Top()->Id() == "first");
  CHECK(pause_events == std::vector<bool>{true});

  // Replacing same Id closes old instance and keeps stack size 1.
  log.clear();
  stack.Push(std::make_unique<StubModal>("first", ModalFlags::PausesMedia, &log));
  CHECK(stack.Size() == 1);
  CHECK(log == std::vector<std::string>{"close:first"});

  // Closing last modal unpauses media.
  stack.Pop();
  CHECK(stack.Empty());
  CHECK(pause_events == std::vector<bool>{true, false});
}

TEST_CASE("FTXUI factory methods render cleanly offscreen and handle confirm events",
          "[ui][factories]") {
  ftxui::Box frame_box;
  auto framed = ModalFrameBuilder()
                    .Title("Settings")
                    .Subtitle("v2")
                    .Hint("Esc close")
                    .Width(40)
                    .ReflectBox(&frame_box)
                    .Build(ftxui::text("Body content"));
  const std::string frame_out = RenderToString(std::move(framed), 50, 12);
  CHECK(frame_out.find("Settings") != std::string::npos);
  CHECK(frame_out.find("Body content") != std::string::npos);
  CHECK(frame_out.find("Esc close") != std::string::npos);
  CHECK(frame_box.x_max > frame_box.x_min);

  std::vector<ftxui::Box> row_boxes;
  auto list_el = MakeSelectableList(
      {
          SelectableRow{.label = "Alpha", .right_badge = "1"},
          SelectableRow{.label = "Beta", .right_badge = "2"},
      },
      SelectableListOptions{.visible_rows = 4, .selected_index = 1},
      &row_boxes);
  const std::string list_out = RenderToString(std::move(list_el), 40, 6);
  CHECK(list_out.find("Alpha") != std::string::npos);
  CHECK(list_out.find("Beta") != std::string::npos);
  CHECK(row_boxes.size() == 2);

  std::vector<ftxui::Box> tab_boxes;
  auto tabs_el = MakeTabBar({"Recent", "Templates", "Search"}, 1, &tab_boxes);
  const std::string tab_out = RenderToString(std::move(tabs_el), 50, 3);
  CHECK(tab_out.find("Templates") != std::string::npos);
  CHECK(tab_boxes.size() == 3);

  auto footer_el =
      MakeStatusFooter(FooterState{.left_note = "Saved", .right_note = "ctx 2k"});
  const std::string footer_out = RenderToString(std::move(footer_el), 40, 1);
  CHECK(footer_out.find("Saved") != std::string::npos);
  CHECK(footer_out.find("ctx 2k") != std::string::npos);

  auto prompt_el = MakePromptBar(PromptBarState{
      .prefix = " / ",
      .text = "hello",
      .cursor_pos = 5,
      .right_count = "1/3 ",
      .term_cols = 40,
      .caret_visible = true,
  });
  const std::string prompt_out = RenderToString(std::move(prompt_el), 40, 1);
  CHECK(prompt_out.find("hello") != std::string::npos);
  CHECK(prompt_out.find("1/3") != std::string::npos);

  // Confirm modal (CWD + Revert factories) keyboard decisions including Cyrillic.
  std::optional<bool> cwd_decision;
  auto cwd_modal = MakeCwdConfirmModal(CwdConfirmSpec{
      .target_path = "/tmp/nonexistent-orgness-dir",
      .lang = Lang::Ru,
      .on_decide = [&](bool v) { cwd_decision = v; },
  });
  (void)RenderToString(cwd_modal->Render(ftxui::text("bg"), 60, 16), 60, 16);
  CHECK(cwd_modal->IsOpen());
  CHECK(cwd_modal->OnEvent(ftxui::Event::Character("д")));
  CHECK_FALSE(cwd_modal->IsOpen());
  REQUIRE(cwd_decision.has_value());
  CHECK(*cwd_decision == true);

  std::optional<bool> revert_decision;
  auto revert_modal = MakeRevertModal(RevertConfirmSpec{
      .conflict_rel_path = "src/main.cpp",
      .lang = Lang::En,
      .on_decide = [&](bool v) { revert_decision = v; },
  });
  // Safe default choice for RevertModal is Cancel (1).
  CHECK(revert_modal->OnEvent(ftxui::Event::Return));
  CHECK_FALSE(revert_modal->IsOpen());
  REQUIRE(revert_decision.has_value());
  CHECK(*revert_decision == false);
}

TEST_CASE("DocViewController operates headless: narrow, filter, edit, undo, delete, switch",
          "[ui][doc_view]") {
  orgness::test::ScopedTempDir tmp_guard("docview_ctrl");
  const auto& tmp_dir = tmp_guard.path;
  const auto file_a = tmp_dir / "session_a.org";
  const auto file_b = tmp_dir / "session_b.org";

  const std::string src_a =
      "#+TITLE: Session A\n"
      "* SYSTEM Rules\n"
      ":PROPERTIES:\n"
      ":ID: sys\n"
      ":END:\n"
      "Stay sharp.\n"
      "* USER First question :focus:\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Hello world\n"
      "** ASSISTANT Reply one\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n"
      "Answer body\n"
      "* USER Second question\n"
      ":PROPERTIES:\n"
      ":ID: u2\n"
      ":END:\n"
      "Another prompt\n";

  const std::string src_b =
      "#+TITLE: Session B\n"
      "* USER Second file node\n"
      ":PROPERTIES:\n"
      ":ID: b1\n"
      ":END:\n"
      "Body B\n";

  REQUIRE(orgness::util::WriteFileAtomic(file_a, src_a).has_value());
  REQUIRE(orgness::util::WriteFileAtomic(file_b, src_b).has_value());

  orgness::org::OrgDocument doc = orgness::org::ParseOrg(src_a);
  ViewerOptions opts;
  opts.file_path = file_a;
  opts.display_name = "session_a.org";
  opts.use_kitty = false;

  std::filesystem::path last_media_dir;
  std::string last_note;
  DocViewController ctrl(
      doc, opts,
      DocViewHost{
          .content_width = [] { return 72; },
          .pane_rows = [] { return 20; },
          .is_focused = [] { return true; },
          .tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); },
          .set_note = [&](std::string n) { last_note = std::move(n); },
          .on_session_dir_changed =
              [&](const std::filesystem::path& p) { last_media_dir = p; },
          .startup_cwd = tmp_dir,
          .kitty_active = false,
      });

  ctrl.LoadIntoView(/*use_initial_collapsed=*/true);
  REQUIRE(ctrl.Segments().size() == 4);

  // Jump & Narrow / Widen.
  CHECK(ctrl.JumpToNode("u1"));
  CHECK(ctrl.ActiveNodeId() == "u1");
  ctrl.NarrowToNode("u1");
  CHECK(ctrl.NarrowRootId() == "u1");
  CHECK(ctrl.Segments().size() == 2);  // u1 + child a1
  ctrl.WidenToFullDocument();
  CHECK(ctrl.NarrowRootId().empty());
  CHECK(ctrl.Segments().size() == 4);

  // Sparse filter matches :focus: tag.
  bool was_active = false;
  std::string prev_q;
  ctrl.BeginSparseFilterPrompt(was_active, prev_q);
  ctrl.CommitSparseFilter(":focus:");
  CHECK(ctrl.FilterActive());
  REQUIRE(ctrl.FilterMatchIds().size() == 1);
  CHECK(ctrl.FilterMatchIds().front() == "u1");
  ctrl.ExitSparseFilter(/*restore_folds=*/true);
  CHECK_FALSE(ctrl.FilterActive());

  // SYSTEM node deletion is rejected; normal node deletion succeeds and undoes cleanly.
  CHECK(ctrl.JumpToNode("sys"));
  CHECK_FALSE(ctrl.DeleteActiveSubtree({}));
  CHECK(doc.Find("sys") != nullptr);

  CHECK(ctrl.JumpToNode("u2"));
  // Blocked if running LLM is inside subtree.
  CHECK_FALSE(ctrl.DeleteActiveSubtree([](std::string_view id) {
    return id == "u2";
  }));
  CHECK(doc.Find("u2") != nullptr);

  // Allowed when not running.
  CHECK(ctrl.DeleteActiveSubtree({}));
  CHECK(doc.Find("u2") == nullptr);
  CHECK(ctrl.Dirty());

  // Undo restores u2; Redo deletes it again.
  CHECK(ctrl.Undo(/*blocked_by_llm=*/false));
  CHECK(doc.Find("u2") != nullptr);
  CHECK(ctrl.Redo(/*blocked_by_llm=*/false));
  CHECK(doc.Find("u2") == nullptr);
  CHECK(ctrl.Undo(/*blocked_by_llm=*/false));

  // SaveDocument writes cleanly and clears dirty flag.
  CHECK(ctrl.SaveDocument(/*force=*/false));
  CHECK_FALSE(ctrl.Dirty());

  // SwitchSessionFile aborts (returns false) if saving dirty edits hits external conflict.
  REQUIRE(ctrl.JumpToNode("u1"));
  REQUIRE(orgness::org::RenameNode(doc, "u1", "First question edited"));
  ctrl.SetDirty(true);
  REQUIRE(orgness::util::WriteFileAtomic(file_a, "* USER Modified externally\n")
              .has_value());
  CHECK_FALSE(
      ctrl.SwitchSessionFile(file_b, "b1", /*blocked_by_active_work=*/false));
  CHECK(ctrl.ExternalConflict());
  CHECK(ctrl.Options().file_path == file_a);

  // Force-save clears conflict, then SwitchSessionFile re-anchors media base dir and loads session B.
  CHECK(ctrl.SaveDocument(/*force=*/true));
  CHECK(ctrl.SwitchSessionFile(file_b, "b1", /*blocked_by_active_work=*/false));
  CHECK(last_media_dir == tmp_dir);
  CHECK(ctrl.ActiveNodeId() == "b1");
  CHECK(ctrl.Options().file_path == file_b);
}

TEST_CASE("BackgroundTimers wakes on scheduled time, resets blink phase, and destroys cleanly via jthread",
          "[ui][timers]") {
  std::mutex mu;
  std::condition_variable cv;
  int wakes = 0;

  {
    BackgroundTimers timers(
        BackgroundTimers::Callbacks{
            .on_wakeup =
                [&] {
                  {
                    const std::lock_guard<std::mutex> lk(mu);
                    ++wakes;
                  }
                  cv.notify_all();
                },
        },
        BackgroundTimers::Config{
            .blink_half_period = std::chrono::milliseconds(30),
            .max_scheduler_sleep = std::chrono::seconds(1),
            .deferred_poke_interval = std::chrono::milliseconds(50),
        });

    timers.SetNextScheduledWakeup(std::chrono::system_clock::now() +
                                  std::chrono::milliseconds(20));
    std::unique_lock<std::mutex> lk(mu);
    const bool woke =
        cv.wait_for(lk, std::chrono::milliseconds(500), [&] { return wakes > 0; });
    CHECK(woke);

    // Clear scheduled wakeup so deferred_poke_interval cannot masquerade as a blink wake.
    timers.SetNextScheduledWakeup(std::nullopt);
    const int before_blink = wakes;
    timers.SetCaretBlinkActive(true, /*reset_phase=*/true);
    CHECK(timers.CaretVisible());
    const bool blinked = cv.wait_for(lk, std::chrono::milliseconds(500), [&] {
      return wakes > before_blink;
    });
    CHECK(blinked);

    // Calling SetCaretBlinkActive(true, reset_phase=true) resets phase to visible immediately.
    timers.SetCaretBlinkActive(true, /*reset_phase=*/true);
    CHECK(timers.CaretVisible());
    timers.SetCaretBlinkActive(false, /*reset_phase=*/true);
    CHECK(timers.CaretVisible());
  }
  SUCCEED();
}

TEST_CASE("platform_io key decoders and UTF-8 Cyrillic search work accurately",
          "[ui][platform_io]") {
  // Bare ESC+O (SS3 prefix) must NOT match Alt+O, whereas CSI-u / modifyOtherKeys must.
  CHECK_FALSE(IsAltLetter(ftxui::Event::Special("\x1bO"), 'o'));
  CHECK(IsAltLetter(ftxui::Event::Special("\x1bo"), 'o'));
  CHECK(IsAltLetter(ftxui::Event::Special("\x1b[111;3u"), 'o'));
  CHECK(IsAltLetter(ftxui::Event::Special("\x1b[27;3;79~"), 'o'));

  CHECK(IsCtrlLetter(ftxui::Event::CtrlZ, 'z'));
  CHECK(IsCtrlLetter(ftxui::Event::Special("\x1b[122;5u"), 'z'));
  CHECK(IsSendPromptEvent(ftxui::Event::Special("\x1b[13;5u")));

  // Cyrillic case-insensitive search returns exact byte offsets into original text.
  const std::string hay = "Привет мир, ПРИВЕТ снова";
  const auto hits = FindMatches(hay, "привет");
  REQUIRE(hits.size() == 2);
  CHECK(hits[0] == 0);
  CHECK(hay.substr(hits[1], 12) == "ПРИВЕТ");
}

TEST_CASE("StartNewUserDraft Ctrl+B nests under LLM Raw subheading while Ctrl+N continues after ASSISTANT",
          "[ui][llm_bridge][doc_view]") {
  const std::string src =
      "* Topic\n"
      ":PROPERTIES:\n"
      ":ID: top\n"
      ":END:\n"
      "\n"
      "** USER Question\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Tell me points\n"
      "\n"
      "** ASSISTANT Reply\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n"
      "Intro text\n"
      "\n"
      "*** 1. First point\n"
      "Details for point one.\n"
      "\n"
      "*** 2. Second point\n"
      "Details for point two.\n"
      "\n"
      "*** TOOL tools (1)\n"
      ":PROPERTIES:\n"
      ":ID: tg1\n"
      ":TOOL_GROUP: t\n"
      ":COLLAPSED: t\n"
      ":END:\n"
      "\n"
      "**** TOOL run_command\n"
      ":PROPERTIES:\n"
      ":ID: t1\n"
      ":TOOL_NAME: run_command\n"
      ":TOOL_STATUS: ok\n"
      ":END:\n";

  orgness::org::OrgDocument doc = orgness::org::ParseOrg(src);
  ViewerOptions opts;
  opts.use_kitty = false;
  DocViewController dv(
      doc, opts,
      DocViewHost{
          .content_width = [] { return 100; },
          .pane_rows = [] { return 30; },
          .is_focused = [] { return true; },
          .tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); },
      });
  LlmBridge bridge(dv, {});

  dv.LoadIntoView(/*use_initial_collapsed=*/true);
  const auto* a1 = doc.Find("a1");
  REQUIRE(a1 != nullptr);
  REQUIRE(a1->children.size() == 3);
  const std::string raw1_id = a1->children[0];
  const std::string raw2_id = a1->children[1];

  // Ensure tool group starts collapsed, then jump onto "*** 1. First point".
  CHECK(dv.SnapshotFoldedNodeIds().contains("tg1"));
  REQUIRE(dv.JumpToNode(raw1_id));
  REQUIRE(dv.ActiveNodeId() == raw1_id);

  // Ctrl+B (as_branch=true) must nest a level-4 USER child directly under raw1
  // (before raw2 and tg1), NOT at the bottom of a1, and enter inline edit.
  bridge.StartNewUserDraft(/*as_branch=*/true);
  REQUIRE(dv.ViewModel().IsEditing());
  const std::string branch1_id = dv.InlineEditNodeId();
  const auto* branch1 = doc.Find(branch1_id);
  REQUIRE(branch1 != nullptr);
  CHECK(branch1->kind == orgness::org::NodeKind::User);
  CHECK(branch1->parent_id == raw1_id);
  CHECK(branch1->level == 4);
  CHECK(branch1->own_start_byte < doc.Find(raw2_id)->own_start_byte);
  CHECK_FALSE(orgness::org::IsNodeReadOnly(doc, branch1_id));
  // Unrelated fold state (collapsed tool group below the insertion) must stay intact.
  CHECK(dv.SnapshotFoldedNodeIds().contains("tg1"));

  // Cancelling empty draft via CommitInlineEdit removes the draft incrementally
  // and keeps raw1/raw2/tg1 folds and raw_source intact.
  dv.SetEditMode(false);
  CHECK_FALSE(dv.CommitInlineEdit());
  CHECK(doc.Find(branch1_id) == nullptr);
  CHECK(dv.ViewModel().Snapshot().source == doc.raw_source);
  CHECK(dv.SnapshotFoldedNodeIds().contains("tg1"));

  // Re-open Ctrl+B on raw1, type text, commit -> stays nested under raw1.
  REQUIRE(dv.JumpToNode(raw1_id));
  bridge.StartNewUserDraft(/*as_branch=*/true);
  REQUIRE(dv.ViewModel().IsEditing());
  const std::string kept_id = dv.InlineEditNodeId();
  REQUIRE(dv.ViewModel().HandleEditEvent(ftxui::Event::Character("H"), 100, 30));
  REQUIRE(dv.ViewModel().HandleEditEvent(ftxui::Event::Character("i"), 100, 30));
  dv.SetEditMode(false);
  CHECK(dv.CommitInlineEdit());
  REQUIRE(doc.Find(kept_id) != nullptr);
  CHECK(doc.Find(kept_id)->parent_id == raw1_id);
  CHECK(doc.Find(kept_id)->title == "Hi");
  CHECK(dv.ViewModel().Snapshot().source == doc.raw_source);
  CHECK(dv.SnapshotFoldedNodeIds().contains("tg1"));

  // A second Ctrl+B on raw1 creates a sibling branch under raw1 with :THREAD: new.
  REQUIRE(dv.JumpToNode(raw1_id));
  bridge.StartNewUserDraft(/*as_branch=*/true);
  REQUIRE(dv.ViewModel().IsEditing());
  const std::string second_id = dv.InlineEditNodeId();
  REQUIRE(doc.Find(second_id) != nullptr);
  CHECK(doc.Find(second_id)->parent_id == raw1_id);
  CHECK(orgness::org::StartsNewThread(*doc.Find(second_id)));
  dv.SetEditMode(false);
  CHECK_FALSE(dv.CommitInlineEdit());

  // Ctrl+N (as_branch=false) on raw1 still climbs to ASSISTANT a1 and adds a
  // linear sibling at level 2 after a1.
  REQUIRE(dv.JumpToNode(raw1_id));
  bridge.StartNewUserDraft(/*as_branch=*/false);
  REQUIRE(dv.ViewModel().IsEditing());
  const std::string linear_id = dv.InlineEditNodeId();
  REQUIRE(doc.Find(linear_id) != nullptr);
  CHECK(doc.Find(linear_id)->parent_id == "top");
  CHECK(doc.Find(linear_id)->level == 2);
  CHECK(doc.Find(linear_id)->own_start_byte > doc.Find("tg1")->own_start_byte);
  dv.SetEditMode(false);
  CHECK_FALSE(dv.CommitInlineEdit());

  // Undo removes the committed branch cleanly via incremental view sync.
  CHECK(dv.Undo(/*blocked_by_llm=*/false));
  CHECK(doc.Find(kept_id) == nullptr);
  CHECK(dv.ViewModel().Snapshot().source == doc.raw_source);

  bridge.Shutdown();
}

TEST_CASE("MaterializeNodeSubheadings makes live LLM headings real nodes for Ctrl+B nesting",
          "[ui][llm_bridge][doc_view][org]") {
  // Start with a fresh ASSISTANT placeholder + pre-existing tool group (as
  // created during a live multi-step LLM run before finalization).
  const std::string src =
      "* Topic\n"
      ":PROPERTIES:\n"
      ":ID: top\n"
      ":END:\n"
      "\n"
      "** USER Prompt\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Write org sections\n"
      "\n"
      "** ASSISTANT THINKING\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":STATUS: running\n"
      ":END:\n"
      "\n"
      "*** TOOL tools (1)\n"
      ":PROPERTIES:\n"
      ":ID: tg1\n"
      ":TOOL_GROUP: t\n"
      ":COLLAPSED: t\n"
      ":END:\n";

  orgness::org::OrgDocument doc = orgness::org::ParseOrg(src);
  ViewerOptions opts;
  opts.use_kitty = false;
  DocViewController dv(
      doc, opts,
      DocViewHost{
          .content_width = [] { return 100; },
          .pane_rows = [] { return 30; },
          .is_focused = [] { return true; },
          .tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); },
      });
  LlmBridge bridge(dv, {});
  dv.LoadIntoView(/*use_initial_collapsed=*/true);

  const std::string llm_reply =
      "Intro paragraph.\n"
      "\n"
      "* Section Alpha\n"
      "#+begin_src org\n"
      "* Fake heading inside src block\n"
      "#+end_src\n"
      "Alpha notes.\n"
      "\n"
      "* Section Beta\n"
      "Beta notes.\n"
      "\n"
      "*** Deep Leaf\n"
      "Leaf details.\n";

  size_t old_len = 0;
  std::string formatted;
  std::ptrdiff_t delta = 0;
  REQUIRE(orgness::org::UpdateAssistantNodeInPlace(
      doc, "a1", "Done reply", "private thought", llm_reply,
      {{"STATUS", "done"}}, old_len, formatted, delta));
  REQUIRE(orgness::org::MaterializeNodeSubheadings(doc, "a1"));
  dv.LoadIntoView(/*use_initial_collapsed=*/false, {"tg1"});

  const auto* a1 = doc.Find("a1");
  REQUIRE(a1 != nullptr);
  // Expect [Section Alpha, Section Beta, tg1] — src block heading ignored,
  // existing tool group stays at the end.
  REQUIRE(a1->children.size() == 3);
  CHECK(a1->children[2] == "tg1");
  CHECK(a1->thinking == "private thought");
  CHECK(a1->body == "Intro paragraph.");

  const auto* alpha = doc.Find(a1->children[0]);
  const auto* beta = doc.Find(a1->children[1]);
  REQUIRE(alpha != nullptr);
  REQUIRE(beta != nullptr);
  CHECK(alpha->kind == orgness::org::NodeKind::Raw);
  CHECK(alpha->level == 3);
  CHECK(alpha->title == "Section Alpha");
  CHECK(alpha->children.empty());
  CHECK(orgness::org::IsNodeReadOnly(doc, alpha->id));

  CHECK(beta->kind == orgness::org::NodeKind::Raw);
  CHECK(beta->level == 3);
  CHECK(beta->title == "Section Beta");
  REQUIRE(beta->children.size() == 1);
  const auto* leaf = doc.Find(beta->children[0]);
  REQUIRE(leaf != nullptr);
  CHECK(leaf->level == 4);
  CHECK(leaf->title == "Deep Leaf");
  CHECK(orgness::org::IsNodeReadOnly(doc, leaf->id));

  // Cursor on LLM-created parent heading "Section Alpha" -> Ctrl+B must nest a
  // level-4 USER child directly inside Alpha (NOT a level-3 sibling!).
  const auto alpha_pos = doc.raw_source.find("*** Section Alpha");
  REQUIRE(alpha_pos != std::string::npos);
  REQUIRE(dv.ViewModel().RevealAndJumpToByte(
      static_cast<uint32_t>(alpha_pos), 100, 30));
  REQUIRE(dv.ActiveNodeId() == alpha->id);

  bridge.StartNewUserDraft(/*as_branch=*/true);
  REQUIRE(dv.ViewModel().IsEditing());
  const std::string nested_id = dv.InlineEditNodeId();
  const auto* nested = doc.Find(nested_id);
  REQUIRE(nested != nullptr);
  CHECK(nested->kind == orgness::org::NodeKind::User);
  CHECK(nested->parent_id == alpha->id);
  CHECK(nested->level == 4);
  CHECK(nested->own_start_byte < doc.Find(beta->id)->own_start_byte);
  dv.SetEditMode(false);
  CHECK_FALSE(dv.CommitInlineEdit());

  // Cursor on normalized "Deep Leaf" (level 4) -> Ctrl+B nests at level 5.
  const auto leaf_pos = doc.raw_source.find("**** Deep Leaf");
  REQUIRE(leaf_pos != std::string::npos);
  REQUIRE(dv.ViewModel().RevealAndJumpToByte(
      static_cast<uint32_t>(leaf_pos), 100, 30));
  REQUIRE(dv.ActiveNodeId() == leaf->id);

  bridge.StartNewUserDraft(/*as_branch=*/true);
  REQUIRE(dv.ViewModel().IsEditing());
  const std::string leaf_branch_id = dv.InlineEditNodeId();
  const auto* leaf_branch = doc.Find(leaf_branch_id);
  REQUIRE(leaf_branch != nullptr);
  CHECK(leaf_branch->parent_id == leaf->id);
  CHECK(leaf_branch->level == 5);
  CHECK(leaf_branch->own_start_byte < doc.Find("tg1")->own_start_byte);
  dv.SetEditMode(false);
  CHECK_FALSE(dv.CommitInlineEdit());

  // Re-materializing is an idempotent no-op.
  CHECK_FALSE(orgness::org::MaterializeNodeSubheadings(doc, "a1"));
  bridge.Shutdown();
}

TEST_CASE("Active enclosing block vertical indent guides get gray bgcolor",
          "[ui][doc_view][factories]") {
  const std::string src =
      "* Topic A\n"
      ":PROPERTIES:\n"
      ":ID: topA\n"
      ":END:\n"
      "intro A\n"
      "\n"
      "** USER Question 1\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "body Q1\n"
      "\n"
      "*** ASSISTANT Reply 1\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n"
      "reply body\n"
      "\n"
      "**** 1. Sub One\n"
      "sub one text\n"
      "\n"
      "**** 2. Sub Two\n"
      "sub two text\n"
      "\n"
      "* Topic B\n"
      ":PROPERTIES:\n"
      ":ID: topB\n"
      ":END:\n"
      "body B\n";

  orgness::org::OrgDocument doc = orgness::org::ParseOrg(src);
  ViewerOptions opts;
  opts.use_kitty = false;
  constexpr int kW = 60;
  constexpr int kH = 30;
  DocViewController dv(
      doc, opts,
      DocViewHost{
          .content_width = [] { return kW; },
          .pane_rows = [] { return kH; },
          .is_focused = [] { return true; },
          .tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); },
      });
  dv.LoadIntoView(/*use_initial_collapsed=*/false);

  const auto* a1 = doc.Find("a1");
  REQUIRE(a1 != nullptr);
  REQUIRE(a1->children.size() == 2);
  const std::string sub1_id = a1->children[0];

  // Jump onto "**** 1. Sub One", then move one row down into "sub one text".
  REQUIRE(dv.JumpToNode(sub1_id));
  dv.ViewModel().MoveCursor(1, kW, kH);

  auto render_screen = [&]() {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(kW),
                                        ftxui::Dimension::Fixed(kH));
    auto elem = dv.ViewComponent()->Render();
    ftxui::Render(screen, elem);
    return screen;
  };

  auto find_row_y = [&](std::string_view needle) -> int {
    const auto& rows = dv.ViewModel().Rows(kW);
    const auto& snap = dv.ViewModel().Snapshot();
    const int scroll_y = dv.ViewModel().ScrollY();
    for (int dy = 0; dy < kH && scroll_y + dy < static_cast<int>(rows.size());
         ++dy) {
      const auto& r = rows[static_cast<size_t>(scroll_y + dy)];
      if (snap.LineText(r.source_line).find(needle) != std::string_view::npos) {
        return dy;
      }
    }
    return -1;
  };

  const ftxui::Color active_bg = ActiveGuideOverlay{}.bg;
  auto screen = render_screen();

  const int y_intro_a = find_row_y("intro A");
  const int y_body_q1 = find_row_y("body Q1");
  const int y_sub1_body = find_row_y("sub one text");
  const int y_sub2_body = find_row_y("sub two text");
  const int y_body_b = find_row_y("body B");
  REQUIRE(y_intro_a >= 0);
  REQUIRE(y_body_q1 >= 0);
  REQUIRE(y_sub1_body >= 0);
  REQUIRE(y_sub2_body >= 0);
  REQUIRE(y_body_b >= 0);

  // Only the immediate enclosing block ("**** 1. Sub One", level 4, col 6)
  // gets gray bgcolor — ancestors (cols 0, 2, 4), siblings, and other roots do not!
  CHECK(screen.CellAt(0, y_intro_a).character == "┃");
  CHECK(screen.CellAt(0, y_intro_a).background_color == ftxui::Color::Default);

  // Inside "sub one text" (depth 4): ONLY col 6 is highlighted with active_bg.
  for (int col : {0, 2, 4}) {
    CHECK(screen.CellAt(col, y_sub1_body).character == "┃");
    CHECK(screen.CellAt(col, y_sub1_body).background_color != active_bg);
  }
  CHECK(screen.CellAt(6, y_sub1_body).character == "┃");
  CHECK(screen.CellAt(6, y_sub1_body).background_color == active_bg);
  CHECK(screen.CellAt(7, y_sub1_body).background_color != active_bg);

  // Inside sibling "sub two text": NO guide column is highlighted.
  for (int col : {0, 2, 4, 6}) {
    CHECK(screen.CellAt(col, y_sub2_body).character == "┃");
    CHECK(screen.CellAt(col, y_sub2_body).background_color ==
          ftxui::Color::Default);
  }

  // Different top-level root "* Topic B": level-1 guide (col 0) is NOT highlighted.
  CHECK(screen.CellAt(0, y_body_b).character == "┃");
  CHECK(screen.CellAt(0, y_body_b).background_color == ftxui::Color::Default);

  // Moving cursor to "body Q1" highlights ONLY Q1's own guide (col 2), not Topic A (col 0).
  REQUIRE(dv.JumpToNode("u1"));
  dv.ViewModel().MoveCursor(1, kW, kH);
  auto q1_screen = render_screen();
  const int qy_body_q1 = find_row_y("body Q1");
  const int qy_sub1_body = find_row_y("sub one text");
  REQUIRE(qy_body_q1 >= 0);
  REQUIRE(qy_sub1_body >= 0);
  CHECK(q1_screen.CellAt(0, qy_body_q1).background_color != active_bg);
  CHECK(q1_screen.CellAt(2, qy_body_q1).character == "┃");
  CHECK(q1_screen.CellAt(2, qy_body_q1).background_color == active_bg);
  // Q1's vertical line stays highlighted through its descendant rows too!
  CHECK(q1_screen.CellAt(0, qy_sub1_body).background_color ==
        ftxui::Color::Default);
  CHECK(q1_screen.CellAt(2, qy_sub1_body).character == "┃");
  CHECK(q1_screen.CellAt(2, qy_sub1_body).background_color == active_bg);
  CHECK(q1_screen.CellAt(4, qy_sub1_body).background_color ==
        ftxui::Color::Default);
  CHECK(q1_screen.CellAt(6, qy_sub1_body).background_color ==
        ftxui::Color::Default);

  // Verify Narrow mode shifts indent base level accurately (narrow to a1, level 3).
  dv.NarrowToNode("a1");
  REQUIRE(dv.JumpToNode(sub1_id));
  dv.ViewModel().MoveCursor(1, kW, kH);
  auto narrow_screen = render_screen();
  const int ny_sub1 = find_row_y("sub one text");
  const int ny_sub2 = find_row_y("sub two text");
  REQUIRE(ny_sub1 >= 0);
  REQUIRE(ny_sub2 >= 0);
  // In narrow mode rooted at level 3 (a1): col 0 = a1 (level 3), col 2 = Sub One/Two (level 4).
  // Only Sub One's bar (col 2) on ny_sub1 is highlighted; a1's bar (col 0) and Sub Two's bar are not.
  CHECK(narrow_screen.CellAt(0, ny_sub1).character == "┃");
  CHECK(narrow_screen.CellAt(0, ny_sub1).background_color != active_bg);
  CHECK(narrow_screen.CellAt(2, ny_sub1).character == "┃");
  CHECK(narrow_screen.CellAt(2, ny_sub1).background_color == active_bg);
  CHECK(narrow_screen.CellAt(0, ny_sub2).background_color ==
        ftxui::Color::Default);
  CHECK(narrow_screen.CellAt(2, ny_sub2).character == "┃");
  CHECK(narrow_screen.CellAt(2, ny_sub2).background_color ==
        ftxui::Color::Default);

  // Skipped levels (* -> **** -> *****) compact guides AND highlight the
  // exact compacted bar column (col 2 for ****, col 4 for *****).
  orgness::org::OrgDocument skip_doc = orgness::org::ParseOrg(
      "* Root\n"
      ":PROPERTIES:\n"
      ":ID: r1\n"
      ":END:\n"
      "root body\n"
      "**** Jumped\n"
      "jumped body\n"
      "***** Child\n"
      "child body\n");
  ViewerOptions skip_opts;
  DocViewController skip_dv(
      skip_doc, skip_opts,
      DocViewHost{
          .content_width = [] { return kW; },
          .pane_rows = [] { return kH; },
          .is_focused = [] { return true; },
          .tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); },
      });
  skip_dv.LoadIntoView(/*use_initial_collapsed=*/false);
  const auto child_pos = skip_doc.raw_source.find("child body");
  REQUIRE(child_pos != std::string::npos);
  REQUIRE(skip_dv.ViewModel().RevealAndJumpToByte(
      static_cast<uint32_t>(child_pos), kW, kH));
  auto skip_scr = ftxui::Screen::Create(ftxui::Dimension::Fixed(kW),
                                        ftxui::Dimension::Fixed(kH));
  auto skip_el = skip_dv.ViewComponent()->Render();
  ftxui::Render(skip_scr, skip_el);
  int y_child = -1;
  for (int dy = 0; dy < kH; ++dy) {
    std::string line_s;
    for (int x = 0; x < kW; ++x) line_s += skip_scr.CellAt(x, dy).character;
    if (line_s.find("child body") != std::string::npos) {
      y_child = dy;
      break;
    }
  }
  REQUIRE(y_child >= 0);
  CHECK(skip_scr.CellAt(0, y_child).character == "┃");
  CHECK(skip_scr.CellAt(0, y_child).background_color != active_bg);
  CHECK(skip_scr.CellAt(2, y_child).character == "┃");
  CHECK(skip_scr.CellAt(2, y_child).background_color != active_bg);
  CHECK(skip_scr.CellAt(4, y_child).character == "┃");
  CHECK(skip_scr.CellAt(4, y_child).background_color == active_bg);
  CHECK(skip_scr.CellAt(6, y_child).character == "c");
}

TEST_CASE("FoldedSearchIndex and DocViewController cached search track edits and clear cleanly",
          "[ui][search]") {
  const std::string src =
      "* USER Поиск Ёжика\n"
      ":PROPERTIES:\n"
      ":ID: s1\n"
      ":END:\n"
      "Первый ёжик в тексте и второй ЕЖИК? Нет, ЁЖИК здесь.\n"
      "** ASSISTANT Ответ\n"
      ":PROPERTIES:\n"
      ":ID: s2\n"
      ":END:\n"
      "Ещё один Ёжик в конце.\n";

  // Standalone FoldedSearchIndex matches FindMatches byte-for-byte.
  const FoldedSearchIndex idx = BuildFoldedSearchIndex(src);
  CHECK(idx.MatchesSource(src));
  CHECK_FALSE(idx.MatchesSource(src + " "));
  const auto direct = FindMatches(src, "ёжик");
  const auto cached = FindMatchesInIndex(idx, "ёжик");
  REQUIRE(cached == direct);
  REQUIRE(cached.size() == 4);

  orgness::org::OrgDocument doc = orgness::org::ParseOrg(src);
  ViewerOptions opts;
  opts.use_kitty = false;
  DocViewController dv(
      doc, opts,
      DocViewHost{
          .content_width = [] { return 80; },
          .pane_rows = [] { return 20; },
          .is_focused = [] { return true; },
          .tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); },
      });
  dv.LoadIntoView(/*use_initial_collapsed=*/false);

  // Incremental typing in Ctrl+F reuses the index and finds exact hits.
  dv.UpdateSearch("ё", /*jump_first=*/true);
  CHECK(dv.SearchHits().size() >= 4);
  dv.UpdateSearch("ёж", /*jump_first=*/true);
  CHECK(dv.SearchHits().size() == 4);
  dv.UpdateSearch("ёжик", /*jump_first=*/true);
  REQUIRE(dv.SearchHits().size() == 4);
  CHECK(dv.SearchIdx() == 0);

  // Step forward and wrap backward.
  CHECK(dv.StepSearchHit(+1));
  CHECK(dv.SearchIdx() == 1);
  CHECK(dv.StepSearchHit(-2));
  CHECK(dv.SearchIdx() == 3);

  // Document mutation invalidates cached index transparently on next StepSearchHit.
  REQUIRE(orgness::org::SetNodeRawBody(doc, "s1", "Больше зверей нет."));
  dv.LoadIntoView(/*use_initial_collapsed=*/false);
  CHECK(dv.StepSearchHit(+1));
  CHECK(dv.SearchHits().size() == 2);

  // ClearSearch resets query, hits, index, and index memory cleanly.
  dv.ClearSearch();
  CHECK(dv.SearchQuery().empty());
  CHECK(dv.SearchHits().empty());
  CHECK(dv.SearchIdx() == -1);
  CHECK_FALSE(dv.StepSearchHit(+1));
}

TEST_CASE("UI regression: pre-render (0,0) click safety, ScheduleModal focus reset, checkbox body sync, EditorController move/restart, TOOL draft climb, narrow guide blank",
          "[ui][regression]") {
  // 1. Pre-render mouse click at (0, 0) must NOT trigger ApprovalModal / ConfirmModal / ScheduleModal.
  {
    ftxui::Mouse m;
    m.button = ftxui::Mouse::Left;
    m.motion = ftxui::Mouse::Pressed;
    m.x = 0;
    m.y = 0;
    const ftxui::Event click00 = ftxui::Event::Mouse("", m);

    std::optional<orgness::llm::ApprovalDecision> ap_dec;
    orgness::llm::ApprovalRequest ap_req{};
    ap_req.id = 1;
    ap_req.tool_name = "run_command";
    ap_req.summary = "rm -rf /";
    ApprovalModalSpec ap_spec{};
    ap_spec.lang = Lang::En;
    ap_spec.request = std::move(ap_req);
    ap_spec.on_decide = [&](uint64_t, orgness::llm::ApprovalDecision d) {
      ap_dec = d;
    };
    auto ap_modal = MakeApprovalModal(std::move(ap_spec));
    CHECK(ap_modal->OnEvent(click00));
    CHECK(ap_modal->IsOpen());
    CHECK_FALSE(ap_dec.has_value());

    std::optional<bool> cf_dec;
    auto cf_modal = MakeCwdConfirmModal(CwdConfirmSpec{
        .target_path = "/tmp/x",
        .lang = Lang::En,
        .on_decide = [&](bool v) { cf_dec = v; },
    });
    CHECK(cf_modal->OnEvent(click00));
    CHECK(cf_modal->IsOpen());
    CHECK_FALSE(cf_dec.has_value());

    // ScheduleModal: focus on Clear on Scheduled tab -> switch to Deadline tab (no existing)
    // must move focus off Clear and Return commits a timestamp (not nullopt).
    std::optional<std::optional<orgness::org::OrgTimestamp>> committed;
    auto sched_ts = orgness::org::ParseOrgTimestamp("<2026-06-01 Mon 10:00>");
    REQUIRE(sched_ts.has_value());
    auto sm = MakeScheduleModal(ScheduleModalSpec{
        .lang = Lang::En,
        .target_node_id = "n1",
        .existing_scheduled = sched_ts,
        .existing_deadline = std::nullopt,
        .on_commit = [&](const std::string&, int,
                         const std::optional<orgness::org::OrgTimestamp>& ts) {
          committed = ts;
        },
    });
    CHECK(sm->OnEvent(click00));
    CHECK(sm->IsOpen());
    // Tab 5 times from Calendar -> Hour -> Minute -> Repeat -> Apply -> Clear.
    for (int i = 0; i < 5; ++i) {
      CHECK(sm->OnEvent(ftxui::Event::Tab));
    }
    // Switch to Deadline tab ('d') which has no existing timestamp.
    CHECK(sm->OnEvent(ftxui::Event::Character('d')));
    // Press Return -> must commit a valid timestamp, NOT Clear (nullopt).
    CHECK(sm->OnEvent(ftxui::Event::Return));
    REQUIRE(committed.has_value());
    CHECK(committed->has_value());
  }

  // 2. Checkbox toggle syncs OrgNode::body as well as doc.raw_source.
  {
    orgness::org::OrgDocument doc = orgness::org::ParseOrg(
        "* USER Checklist\n"
        ":PROPERTIES:\n"
        ":ID: u1\n"
        ":END:\n"
        "- [ ] First item\n"
        "- [ ] Second item\n");
    ViewerOptions opts;
    opts.use_kitty = false;
    DocViewController dv(
        doc, opts,
        DocViewHost{
            .content_width = [] { return 60; },
            .pane_rows = [] { return 20; },
            .is_focused = [] { return true; },
            .tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); },
        });
    dv.LoadIntoView(/*use_initial_collapsed=*/false);
    const size_t pos = doc.raw_source.find("- [ ] First item");
    REQUIRE(pos != std::string::npos);
    REQUIRE(dv.ViewModel().RevealAndJumpToByte(static_cast<uint32_t>(pos), 60, 20));
    REQUIRE(dv.ToggleCheckboxAtCursor());
    CHECK(doc.raw_source.find("- [X] First item") != std::string::npos);
    CHECK(doc.Find("u1")->body.find("- [X] First item") != std::string::npos);
  }

  // 3. Narrow-terminal blank line inside deeply nested block must NOT falsely highlight ancestor bar.
  {
    orgness::org::OrgDocument doc = orgness::org::ParseOrg(
        "* L1\n"
        "** L2\n"
        "*** L3\n"
        "**** L4\n"
        "***** L5\n"
        "****** L6\n"
        "deep line 1\n"
        "\n"
        "deep line 2\n");
    ViewerOptions opts;
    opts.use_kitty = false;
    constexpr int kNarrowW = 24;  // max_levels = (24 - 16) / 2 = 4 (< 6)
    constexpr int kH = 15;
    DocViewController dv(
        doc, opts,
        DocViewHost{
            .content_width = [] { return kNarrowW; },
            .pane_rows = [] { return kH; },
            .is_focused = [] { return true; },
            .tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); },
        });
    dv.LoadIntoView(/*use_initial_collapsed=*/false);
    const size_t blank_pos = doc.raw_source.find("deep line 1\n") + 12;
    REQUIRE(dv.ViewModel().RevealAndJumpToByte(
        static_cast<uint32_t>(blank_pos), kNarrowW, kH));
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(kNarrowW),
                                        ftxui::Dimension::Fixed(kH));
    auto elem = dv.ViewComponent()->Render();
    ftxui::Render(screen, elem);
    const ftxui::Color active_bg = ActiveGuideOverlay{}.bg;
    // None of the visible ancestor bars (cols 0, 2, 4, 6) should be falsely highlighted.
    for (int y = 0; y < kH; ++y) {
      for (int col : {0, 2, 4, 6}) {
        CHECK(screen.CellAt(col, y).background_color != active_bg);
      }
    }
  }

  // 4. EditorController move-construction + rapid StartBabel restart is thread/ASan safe.
  {
    std::atomic<int> wakes{0};
    EditorController ec1([&] { wakes.fetch_add(1, std::memory_order_relaxed); });
    EditorController ec2(std::move(ec1));
    orgness::util::BabelRequest r1;
    r1.language = "sh";
    r1.code = "sleep 2; echo first";
    ec2.StartBabel(r1, "n1", 0, r1.code);

    orgness::util::BabelRequest r2;
    r2.language = "sh";
    r2.code = "echo second";
    ec2.StartBabel(r2, "n1", 0, r2.code);

    std::optional<BabelCompleted> done;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (!done.has_value() && std::chrono::steady_clock::now() < deadline) {
      done = ec2.ReapBabelIfDone(/*allow_deliver=*/true);
      if (!done) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(done.has_value());
    CHECK(done->outcome.formatted_result.find("second") != std::string::npos);
    ec2.Shutdown();
  }

  // 5. LlmBridge::StartNewUserDraft from TOOL node climbs to ASSISTANT for Ctrl+B & Ctrl+N,
  // and RefreshFooterBadges / InvalidateFooterCache work purely.
  {
    orgness::org::OrgDocument doc = orgness::org::ParseOrg(
        "* USER Ask\n"
        ":PROPERTIES:\n"
        ":ID: u1\n"
        ":END:\n"
        "Hi\n"
        "* ASSISTANT Reply\n"
        ":PROPERTIES:\n"
        ":ID: a1\n"
        ":INPUT_TOKENS: 1500\n"
        ":END:\n"
        "Done\n"
        "** TOOL tools (1)\n"
        ":PROPERTIES:\n"
        ":ID: tg1\n"
        ":TOOL_GROUP: t\n"
        ":END:\n"
        "*** TOOL read_file\n"
        ":PROPERTIES:\n"
        ":ID: t1\n"
        ":TOOL_NAME: read_file\n"
        ":END:\n");
    ViewerOptions opts;
    opts.use_kitty = false;
    DocViewController dv(
        doc, opts,
        DocViewHost{
            .content_width = [] { return 80; },
            .pane_rows = [] { return 20; },
            .is_focused = [] { return true; },
            .tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); },
        });
    LlmBridge bridge(dv, {});
    dv.LoadIntoView(/*use_initial_collapsed=*/false);
    REQUIRE(dv.JumpToNode("t1"));
    bridge.StartNewUserDraft(/*as_branch=*/true);
    REQUIRE(dv.ViewModel().IsEditing());
    const std::string bid = dv.InlineEditNodeId();
    REQUIRE(doc.Find(bid) != nullptr);
    CHECK(doc.Find(bid)->parent_id == "a1");
    dv.SetEditMode(false);
    CHECK_FALSE(dv.CommitInlineEdit());

    REQUIRE(dv.JumpToNode("a1"));
    bridge.RefreshFooterBadges();
    CHECK(bridge.ContextFooterBadge().find("ctx") != std::string::npos);
    bridge.InvalidateFooterCache();
    bridge.RefreshFooterBadges();
    CHECK(bridge.ContextFooterBadge().find("ctx") != std::string::npos);
    bridge.Shutdown();
  }

  // 6. Dangerous mode toggles, mutual exclusion with Plan Mode, Org MODE inheritance,
  // and bold red footer alert rendering.
  {
    auto alert_footer = MakeStatusFooter(FooterState{
        .left_note = "",
        .right_note = "ctx 1k",
        .right_alert = "DANGEROUS (no-ask)",
    });
    const std::string rendered = RenderToString(std::move(alert_footer), 50, 1);
    CHECK(rendered.find("DANGEROUS (no-ask)") != std::string::npos);
    CHECK(rendered.find("ctx 1k") != std::string::npos);

    orgness::org::OrgDocument doc = orgness::org::ParseOrg(
        "#+MODE: dangerous\n"
        "* USER Inherited Dangerous\n"
        ":PROPERTIES:\n"
        ":ID: u_dang\n"
        ":END:\n"
        "run\n"
        "** USER Explicit Normal\n"
        ":PROPERTIES:\n"
        ":ID: u_norm\n"
        ":MODE: normal\n"
        ":END:\n"
        "ask\n"
        "** USER Explicit Plan\n"
        ":PROPERTIES:\n"
        ":ID: u_plan\n"
        ":MODE: plan\n"
        ":END:\n"
        "readonly\n");
    ViewerOptions opts;
    opts.use_kitty = false;
    DocViewController dv(
        doc, opts,
        DocViewHost{
            .content_width = [] { return 80; },
            .pane_rows = [] { return 20; },
            .is_focused = [] { return true; },
            .tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); },
        });
    LlmBridge bridge(dv, {});
    dv.LoadIntoView(/*use_initial_collapsed=*/false);

    // File-level #+MODE: dangerous makes u_dang effective dangerous.
    REQUIRE(dv.JumpToNode("u_dang"));
    bridge.RefreshFooterBadges();
    CHECK_FALSE(bridge.DangerousMode());
    CHECK(bridge.EffectiveDangerousMode());
    CHECK_FALSE(bridge.EffectivePlanMode());

    // :MODE: normal cancels inherited #+MODE: dangerous.
    REQUIRE(dv.JumpToNode("u_norm"));
    bridge.RefreshFooterBadges();
    CHECK_FALSE(bridge.EffectiveDangerousMode());
    CHECK_FALSE(bridge.EffectivePlanMode());

    // :MODE: plan wins even when runtime DangerousMode toggle is turned ON!
    REQUIRE(dv.JumpToNode("u_plan"));
    bridge.SetDangerousMode(true);
    CHECK(bridge.DangerousMode());
    CHECK_FALSE(bridge.PlanMode());
    CHECK(bridge.EffectivePlanMode());
    CHECK_FALSE(bridge.EffectiveDangerousMode());

    // TogglePlanMode turns Plan ON and clears DangerousMode; ToggleDangerousMode reverses.
    bridge.TogglePlanMode();
    CHECK(bridge.PlanMode());
    CHECK_FALSE(bridge.DangerousMode());
    bridge.ToggleDangerousMode();
    CHECK(bridge.DangerousMode());
    CHECK_FALSE(bridge.PlanMode());

    // On u_norm, runtime DangerousMode toggle makes it effective dangerous.
    REQUIRE(dv.JumpToNode("u_norm"));
    bridge.RefreshFooterBadges();
    CHECK(bridge.EffectiveDangerousMode());
    bridge.Shutdown();
  }
}

TEST_CASE("ApprovalModal embeds fixed-size Org view with folding, full command scroll, and button decisions",
          "[ui][modal][approval]") {
  // 1. BuildApprovalOrgSource preserves full multi-line command + escapes Org markers.
  std::string long_cmd;
  for (int i = 1; i <= 40; ++i) {
    if (i > 1) long_cmd.push_back('\n');
    long_cmd += "echo LINE_" + std::to_string(i) + "_PAYLOAD_CONTENT";
  }
  long_cmd += "\n* not_a_heading\n#+end_src\necho FINAL_TAIL_MARKER";

  orgness::llm::ApprovalRequest short_req{};
  short_req.id = 1;
  short_req.tool_name = "run_command";
  short_req.summary = "ls";
  short_req.suggested_pattern = "ls";
  short_req.workspace_dir = "/tmp/demo-ws";
  short_req.arguments_json = R"({"command":"ls"})";

  orgness::llm::ApprovalRequest long_req{};
  long_req.id = 2;
  long_req.tool_name = "run_command";
  long_req.summary = "echo LINE_1_PAYLOAD_CONTENT";
  long_req.suggested_pattern = "echo LINE_1_PAYLOAD_CONTENT";
  long_req.workspace_dir = "/tmp/very-important-workspace-dir";
  long_req.arguments_json = nlohmann::json{{"command", long_cmd},
                                           {"timeout_sec", 45}}
                                .dump();

  const std::string org_src = BuildApprovalOrgSource(long_req, Lang::En);
  CHECK(org_src.find("* TOOL run_command ") != std::string::npos);
  CHECK(org_src.find("#+begin_src bash\n") != std::string::npos);
  CHECK(org_src.find(",* not_a_heading") != std::string::npos);
  CHECK(org_src.find(",#+end_src") != std::string::npos);
  CHECK(org_src.find("FINAL_TAIL_MARKER") != std::string::npos);
  CHECK(org_src.find(":TIMEOUT_SEC: 45") != std::string::npos);
  CHECK(org_src.find("** Arguments\n") != std::string::npos);

  // edit_file produces diff block, write_file infers C++ language.
  orgness::llm::ApprovalRequest edit_req{};
  edit_req.tool_name = "edit_file";
  edit_req.summary = "src/a.cpp";
  edit_req.arguments_json =
      R"({"path":"src/a.cpp","old_string":"int a = 1;","new_string":"int a = 2;"})";
  const std::string edit_org = BuildApprovalOrgSource(edit_req, Lang::En);
  CHECK(edit_org.find("#+begin_src diff\n") != std::string::npos);
  CHECK(edit_org.find("- int a = 1;") != std::string::npos);
  CHECK(edit_org.find("+ int a = 2;") != std::string::npos);

  orgness::llm::ApprovalRequest write_req{};
  write_req.tool_name = "write_file";
  write_req.summary = "src/new.cpp";
  write_req.arguments_json =
      R"({"path":"src/new.cpp","content":"int main() { return 0; }\n"})";
  const std::string write_org = BuildApprovalOrgSource(write_req, Lang::En);
  CHECK(write_org.find("#+begin_src cpp\n") != std::string::npos);

  // 2. Fixed modal dimensions: tiny "ls" and huge 40-line script occupy the
  // EXACT same bounding box on the same screen size!
  constexpr int kScreenW = 120;
  constexpr int kScreenH = 36;
  const ftxui::Color modal_bg = ftxui::Color::RGB(22, 24, 30);

  auto measure_modal_bounds = [&](IModal& modal) {
    auto scr = ftxui::Screen::Create(ftxui::Dimension::Fixed(kScreenW),
                                     ftxui::Dimension::Fixed(kScreenH));
    auto el = modal.Render(ftxui::filler(), kScreenW, kScreenH);
    ftxui::Render(scr, el);
    ftxui::Box bounds{.x_min = kScreenW, .x_max = -1, .y_min = kScreenH, .y_max = -1};
    std::string plain;
    plain.reserve(static_cast<size_t>(kScreenW * kScreenH));
    for (int y = 0; y < kScreenH; ++y) {
      for (int x = 0; x < kScreenW; ++x) {
        const auto& cell = scr.CellAt(x, y);
        if (cell.background_color == modal_bg) {
          bounds.x_min = std::min(bounds.x_min, x);
          bounds.x_max = std::max(bounds.x_max, x);
          bounds.y_min = std::min(bounds.y_min, y);
          bounds.y_max = std::max(bounds.y_max, y);
        }
        plain += cell.character.empty() ? " " : cell.character;
      }
      plain.push_back('\n');
    }
    return std::pair{bounds, plain};
  };

  auto short_modal = MakeApprovalModal(ApprovalModalSpec{
      .lang = Lang::En,
      .request = short_req,
      .on_decide = nullptr,
      .on_cancel_run = nullptr,
  });
  std::optional<orgness::llm::ApprovalDecision> decision;
  auto long_modal = MakeApprovalModal(ApprovalModalSpec{
      .lang = Lang::En,
      .request = long_req,
      .on_decide = [&](uint64_t, orgness::llm::ApprovalDecision d) { decision = d; },
      .on_cancel_run = nullptr,
  });

  const auto [short_box, short_str] = measure_modal_bounds(*short_modal);
  const auto [long_box, long_str_initial] = measure_modal_bounds(*long_modal);
  CHECK(short_box.x_max - short_box.x_min + 1 == 96);
  CHECK(short_box.y_max - short_box.y_min + 1 == 26);
  CHECK(short_box == long_box);
  CHECK(short_str.find("ls") != std::string::npos);

  // 3. :PROPERTIES: starts folded, Tab expands it; End scrolls down to the tail
  // of the 40-line command; ArrowRight + Return selects AllowSession.
  CHECK(long_str_initial.find(":TIMEOUT_SEC:") == std::string::npos);
  CHECK(long_str_initial.find("LINE_1_PAYLOAD_CONTENT") != std::string::npos);
  CHECK(long_str_initial.find("FINAL_TAIL_MARKER") == std::string::npos);

  // Cursor starts at line 0 (* TOOL ...); ArrowDown lands on :PROPERTIES:, Tab unfolds it.
  REQUIRE(long_modal->OnEvent(ftxui::Event::ArrowDown));
  REQUIRE(long_modal->OnEvent(ftxui::Event::Tab));
  const auto [unfolded_box, unfolded_str] = measure_modal_bounds(*long_modal);
  CHECK(unfolded_box == long_box);  // Modal size stays fixed after unfolding!
  CHECK(unfolded_str.find(":TIMEOUT_SEC: 45") != std::string::npos);

  // End jumps to bottom of Org pane so user can inspect the very last line of the command.
  REQUIRE(long_modal->OnEvent(ftxui::Event::End));
  const auto [scrolled_box, scrolled_str] = measure_modal_bounds(*long_modal);
  CHECK(scrolled_box == long_box);
  CHECK(scrolled_str.find("FINAL_TAIL_MARKER") != std::string::npos);

  // ArrowRight selects Always, Return confirms AllowSession.
  REQUIRE(long_modal->OnEvent(ftxui::Event::ArrowRight));
  REQUIRE(long_modal->OnEvent(ftxui::Event::Return));
  CHECK_FALSE(long_modal->IsOpen());
  REQUIRE(decision.has_value());
  CHECK(*decision == orgness::llm::ApprovalDecision::AllowSession);
}

TEST_CASE("Error ASSISTANT nodes stay visible in red text and do not pollute BuildContext",
          "[ui][error][context]") {
  const std::string src =
      "* USER ask something\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Hello model\n\n"
      "* ASSISTANT ERROR HTTP 402: Insufficient Balance\n"
      ":PROPERTIES:\n"
      ":ID: a_err\n"
      ":STATUS: error\n"
      ":END:\n"
      "HTTP 402: Insufficient Balance (request_id: abc)\n\n"
      "* USER follow up\n"
      ":PROPERTIES:\n"
      ":ID: u2\n"
      ":END:\n"
      "Try again\n";
  orgness::org::OrgDocument doc = orgness::org::ParseOrg(src);
  REQUIRE(doc.Find("a_err") != nullptr);
  CHECK(doc.Find("a_err")->status == orgness::org::NodeStatus::Error);

  // BuildContext on u2 must NOT send the failed error node text as an assistant reply.
  const auto ctx = orgness::llm::BuildContext(doc, "u2", {}, {}, false, false);
  for (const auto& m : ctx.messages) {
    CHECK(m.text.find("Insufficient Balance") == std::string::npos);
  }

  // DocViewController highlights error headline & body in vivid red RGB(248, 113, 113).
  ViewerOptions opts;
  opts.display_name = "err.org";
  DocViewHost host;
  host.content_width = [] { return 90; };
  host.pane_rows = [] { return 20; };
  host.is_focused = [] { return true; };
  DocViewController dv(doc, opts, std::move(host));
  dv.LoadIntoView(/*use_initial_collapsed=*/false, {});

  auto scr = ftxui::Screen::Create(ftxui::Dimension::Fixed(90),
                                   ftxui::Dimension::Fixed(20));
  ftxui::Render(scr, dv.ViewModel().Render(90, 20, /*focused=*/true));

  const ftxui::Color err_red = ftxui::Color::RGB(248, 113, 113);
  bool found_red_title = false;
  bool found_red_body = false;
  for (int y = 0; y < 20; ++y) {
    std::string row_txt;
    for (int x = 0; x < 90; ++x) {
      row_txt += scr.CellAt(x, y).character.empty() ? " " : scr.CellAt(x, y).character;
    }
    if (const size_t pos = row_txt.find("Insufficient"); pos != std::string::npos) {
      const bool is_red = scr.CellAt(static_cast<int>(pos), y).foreground_color == err_red;
      if (row_txt.find("request_id") != std::string::npos) {
        found_red_body = is_red;
      } else {
        found_red_title = is_red;
      }
    }
  }
  CHECK(found_red_title);
  CHECK(found_red_body);

  // Alt+P key recognizer accepts both Event::AltP and Kitty/xterm ESC+p sequences.
  CHECK(IsAltLetter(ftxui::Event::Special("\x1bp"), 'p'));
  CHECK(IsAltLetter(ftxui::Event::Special("\x1b[112;3u"), 'p'));
}

TEST_CASE("Streaming live updates preserve DocRevision, patch ThreadMode incrementally, and batch tool persistence",
          "[ui][streaming][tools]") {
  const std::string src =
      "* USER Prompt\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Run analysis\n\n"
      "** ASSISTANT THINKING\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":STATUS: running\n"
      ":END:\n"
      ":THINKING:\n"
      "Start\n"
      ":END:\n\n"
      "* USER Sibling\n"
      ":PROPERTIES:\n"
      ":ID: u2\n"
      ":END:\n"
      "Other branch\n";
  orgness::org::OrgDocument doc = orgness::org::ParseOrg(src);

  ViewerOptions opts;
  opts.display_name = "stream.org";
  DocViewHost host;
  host.content_width = [] { return 80; };
  host.pane_rows = [] { return 24; };
  host.is_focused = [] { return true; };
  DocViewController dv(doc, opts, std::move(host));
  dv.LoadIntoView(/*use_initial_collapsed=*/false, {});
  const uint64_t rev_before = dv.DocRevision();

  // Stream Cyrillic + multi-line thinking chunks in full-doc mode.
  std::string thinking = "Start";
  for (std::string_view chunk : {" раз", " два", "\nСтрока 2", " продолжение"}) {
    thinking += chunk;
    size_t old_len = 0;
    std::string formatted;
    std::ptrdiff_t delta = 0;
    REQUIRE(orgness::org::UpdateAssistantNodeInPlace(
        dv.Doc(), "a1", "THINKING", thinking, {}, {}, old_len, formatted,
        delta));
    REQUIRE(dv.ApplyAssistantLiveUpdate("a1", old_len, formatted, delta));
    CHECK(dv.DocRevision() == rev_before);
    CHECK(dv.ViewModel().Snapshot().source == dv.Doc().raw_source);
  }

  // Switch into ThreadMode on a1 and stream visible answer text incrementally.
  dv.SetThreadMode(true, "a1");
  dv.LoadIntoView(/*use_initial_collapsed=*/false, {});
  const uint64_t rev_thread = dv.DocRevision();
  std::string answer = "Ответ";
  for (std::string_view chunk : {" на", " вопрос", " готов"}) {
    answer += chunk;
    size_t old_len = 0;
    std::string formatted;
    std::ptrdiff_t delta = 0;
    REQUIRE(orgness::org::UpdateAssistantNodeInPlace(
        dv.Doc(), "a1", "STREAMING (2 tools)", thinking, answer, {}, old_len,
        formatted, delta));
    REQUIRE(dv.ApplyAssistantLiveUpdate("a1", old_len, formatted, delta));
    CHECK(dv.DocRevision() == rev_thread);
    CHECK(dv.ViewModel().Snapshot().source.find(answer) != std::string::npos);
    CHECK(dv.ViewModel().Snapshot().source.find("Other branch") ==
          std::string::npos);
  }

  // Batch tool persistence creates TOOL_GROUP and all tool children in one
  // rebuild, and a second batch appends cleanly and updates tools (N).
  std::vector<std::pair<int, orgness::org::ToolNodeRecord>> batch1;
  for (int i = 0; i < 3; ++i) {
    orgness::org::ToolNodeRecord r;
    r.tool_call_id = "call_" + std::to_string(i);
    r.tool_name = "read_file";
    r.summary = "f" + std::to_string(i) + ".cpp";
    r.args_json = R"({"path":"f.cpp"})";
    r.output = "content " + std::to_string(i);
    r.collapsed = true;
    r.persist_node = true;
    batch1.emplace_back(1, std::move(r));
  }
  std::string group_id;
  bool created_group = false;
  std::vector<std::string> added1;
  REQUIRE(orgness::org::AppendToolNodesBatch(
      dv.Doc(), "a1", batch1, &group_id, &created_group, &added1));
  CHECK(created_group);
  CHECK_FALSE(group_id.empty());
  CHECK(added1.size() == 3);
  REQUIRE(dv.Doc().Find(group_id) != nullptr);
  CHECK(dv.Doc().Find(group_id)->title == "tools (3)");

  // Round-trip raw_source through ParseOrg to confirm structural fidelity.
  {
    const auto reparsed = orgness::org::ParseOrg(dv.Doc().raw_source);
    const auto* rgrp = reparsed.Find(group_id);
    REQUIRE(rgrp != nullptr);
    CHECK(rgrp->title == "tools (3)");
    CHECK(rgrp->children.size() == 3);
  }

  // Second batch reuses existing group and updates title to tools (5).
  std::vector<std::pair<int, orgness::org::ToolNodeRecord>> batch2;
  for (int i = 3; i < 5; ++i) {
    orgness::org::ToolNodeRecord r;
    r.tool_call_id = "call_" + std::to_string(i);
    r.tool_name = "run_command";
    r.summary = "cmd " + std::to_string(i);
    r.args_json = R"({"command":"echo ok"})";
    r.output = "ok";
    r.collapsed = true;
    r.persist_node = true;
    batch2.emplace_back(2, std::move(r));
  }
  std::string group_id2;
  bool created_group2 = true;
  std::vector<std::string> added2;
  REQUIRE(orgness::org::AppendToolNodesBatch(
      dv.Doc(), "a1", batch2, &group_id2, &created_group2, &added2));
  CHECK_FALSE(created_group2);
  CHECK(group_id2 == group_id);
  CHECK(added2.size() == 2);
  CHECK(dv.Doc().Find(group_id)->title == "tools (5)");
  const auto reparsed2 = orgness::org::ParseOrg(dv.Doc().raw_source);
  REQUIRE(reparsed2.Find(group_id) != nullptr);
  CHECK(reparsed2.Find(group_id)->title == "tools (5)");
  CHECK(reparsed2.Find(group_id)->children.size() == 5);
}

TEST_CASE("DocViewController::TryBeginInlineEditAtVisualPos enters inline edit on USER rows and leaves ASSISTANT rows for view selection",
          "[ui][edit][selection]") {
  const std::string src =
      "* USER Prompt\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Editable user body\n"
      "** ASSISTANT Answer\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n"
      "Read-only assistant reply\n";
  auto doc = orgness::org::ParseOrg(src);
  ViewerOptions opts;
  opts.display_name = "sel.org";

  DocViewHost host;
  host.content_width = [] { return 60; };
  host.pane_rows = [] { return 20; };
  host.is_focused = [] { return true; };
  host.tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); };
  host.set_note = [](std::string) {};

  DocViewController dv(doc, opts, std::move(host));
  dv.LoadIntoView(/*use_initial_collapsed=*/false);
  dv.SetEditMode(true);

  const auto& rows = dv.ViewModel().Rows(60);
  int user_vrow = -1;
  int assistant_vrow = -1;
  for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
    const std::string_view line =
        dv.ViewModel().Snapshot().LineText(rows[static_cast<size_t>(i)].source_line);
    if (line == "Editable user body") user_vrow = i;
    if (line == "Read-only assistant reply") assistant_vrow = i;
  }
  REQUIRE(user_vrow >= 0);
  REQUIRE(assistant_vrow >= 0);

  // Clicking on read-only ASSISTANT row must NOT start inline editing so mouse
  // drag can fall through to tmux-style view selection.
  CHECK_FALSE(dv.TryBeginInlineEditAtVisualPos(assistant_vrow, 6));
  CHECK_FALSE(dv.ViewModel().IsEditing());

  // Clicking on editable USER row enters inline edit cleanly.
  CHECK(dv.TryBeginInlineEditAtVisualPos(user_vrow, 6));
  CHECK(dv.ViewModel().IsEditing());
  dv.CommitInlineEdit();
  CHECK_FALSE(dv.ViewModel().IsEditing());
}

TEST_CASE("Review Wave 2 UI: read-only checkbox blocked, QuestionModal Cyrillic Other, and ApprovalModal narrow/Escape-selection",
          "[ui][modals][regression]") {
  // 1. Toggling a checkbox inside a read-only {ASSISTANT} node is blocked.
  {
    orgness::org::OrgDocument doc = orgness::org::ParseOrg(
        "* Topic\n"
        "** ASSISTANT Reply\n"
        ":PROPERTIES:\n"
        ":ID: a1\n"
        ":STATUS: done\n"
        ":END:\n"
        "- [ ] cannot toggle\n");
    const std::string before = doc.raw_source;
    ViewerOptions opts;
    std::string note;
    DocViewHost host;
    host.content_width = [] { return 60; };
    host.pane_rows = [] { return 20; };
    host.is_focused = [] { return true; };
    host.tr = [](TextKey k) { return std::string(Tr(Lang::En, k)); };
    host.set_note = [&](std::string s) { note = std::move(s); };

    DocViewController dv(doc, opts, std::move(host));
    dv.LoadIntoView(/*use_initial_collapsed=*/false);
    const auto pos = doc.raw_source.find("- [ ]");
    REQUIRE(pos != std::string::npos);
    REQUIRE(dv.ViewModel().RevealAndJumpToByte(static_cast<uint32_t>(pos), 60,
                                               20));
    (void)dv.ViewComponent()->OnEvent(ftxui::Event::Return);
    CHECK(doc.raw_source == before);
    CHECK(doc.raw_source.find("- [ ] cannot toggle") != std::string::npos);
    CHECK_FALSE(dv.Dirty());
    CHECK_FALSE(note.empty());
  }

  // 2. QuestionModal accepts multi-byte UTF-8 Cyrillic as the first char on "Other:".
  {
    orgness::llm::QuestionRequest qr;
    qr.id = 7;
    qr.question = "Choice?";
    qr.options = {"Opt A"};
    std::optional<orgness::llm::QuestionAnswer> ans;
    auto modal = MakeQuestionModal(QuestionModalSpec{
        .lang = Lang::Ru,
        .request = qr,
        .on_submit = [&](uint64_t, orgness::llm::QuestionAnswer a) {
          ans = std::move(a);
        },
        .on_cancel_run = {},
    });
    auto bg = ftxui::text("");
    (void)modal->Render(bg, 60, 20);
    // ArrowDown moves cursor from option 0 to "Other:" (index 1).
    CHECK(modal->OnEvent(ftxui::Event::ArrowDown));
    // Typing Cyrillic "П" then "р" then Return submits "Пр".
    CHECK(modal->OnEvent(ftxui::Event::Character("П")));
    CHECK(modal->OnEvent(ftxui::Event::Character("р")));
    CHECK(modal->OnEvent(ftxui::Event::Return));
    REQUIRE(ans.has_value());
    CHECK_FALSE(ans->cancelled);
    CHECK(ans->custom_text == "Пр");
  }

  // 3. ApprovalModal renders safely on narrow/short terminals and cancels active
  // text selection on Escape instead of immediately denying.
  {
    orgness::llm::ApprovalRequest ar;
    ar.id = 9;
    ar.tool_name = "run_command";
    ar.summary = "echo hello world";
    ar.arguments_json = R"({"command":"echo hello world"})";
    ar.suggested_pattern = "echo *";
    std::optional<orgness::llm::ApprovalDecision> decision;
    auto modal = MakeApprovalModal(ApprovalModalSpec{
        .lang = Lang::En,
        .request = ar,
        .on_decide = [&](uint64_t, orgness::llm::ApprovalDecision d) {
          decision = d;
        },
        .on_cancel_run = {},
    });
    // Narrow/short terminal render must not crash or overflow.
    auto scr = ftxui::Screen::Create(ftxui::Dimension::Fixed(36),
                                     ftxui::Dimension::Fixed(10));
    ftxui::Render(scr, modal->Render(ftxui::text(""), 36, 10));
    CHECK(modal->IsOpen());
    CHECK_FALSE(decision.has_value());
    // Escape without active selection denies cleanly.
    CHECK(modal->OnEvent(ftxui::Event::Escape));
    REQUIRE(decision.has_value());
    CHECK(*decision == orgness::llm::ApprovalDecision::Deny);
  }
}
