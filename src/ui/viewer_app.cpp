#include "ui/viewer_app_internal.hpp"

#include "ftxui-kitty/component/component_options.hpp"
#include "ftxui-kitty/dom/graphics.hpp"
#include "org/schedule.hpp"
#include "org/sparse_filter.hpp"
#include "ui/session_manager.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <chrono>
#include <unistd.h>
#include <utility>

namespace orgness::ui {

ViewerApp::Impl::Impl(org::OrgDocument& d, const ViewerOptions& opts)
    : doc(d), options(opts) {
  kitty_active = options.use_kitty && ftxui::TerminalSupportsKittyGraphics();
  std::error_code cwd_ec;
  startup_cwd = std::filesystem::current_path(cwd_ec);
  if (cwd_ec) startup_cwd.clear();

  const std::string initial_disk =
      doc.raw_disk_source.empty() ? doc.raw_source : doc.raw_disk_source;
  const std::string initial_clean = doc.raw_source;
  if (!startup_cwd.empty() && !doc.GetFileKeyword("CWD").has_value()) {
    const std::string pre = org::GetDocumentPreamble(doc);
    const std::string next_pre =
        pre.empty() ? ("#+CWD: " + startup_cwd.string())
                    : (pre + "\n#+CWD: " + startup_cwd.string());
    org::SetDocumentPreamble(doc, next_pre);
  }
  std::vector<std::string> skipped_logs;
  (void)org::SkipOverdueSchedules(doc, std::chrono::system_clock::now(),
                                  &skipped_logs);
  for (const auto& entry : skipped_logs) {
    util::Log().info("schedule skipped overdue on startup: {}", entry);
  }
  if (const size_t rec = org::RecoverStaleRunningNodes(doc); rec > 0) {
    util::Log().info("recovered {} stale running/waiting node(s) on startup",
                     rec);
  }

  screen.ForceHandleCtrlC(false);
  screen.ForceHandleCtrlZ(false);

  auto post_wakeup = [this]() { PostWakeup(); };

  media = std::make_unique<MediaController>(
      kitty_active, options.file_path.parent_path(), post_wakeup);
  editor = std::make_unique<EditorController>(post_wakeup);
  timers = std::make_unique<BackgroundTimers>(
      BackgroundTimers::Callbacks{.on_wakeup = post_wakeup});
  modals = std::make_unique<ModalStack>(
      [this](bool paused) { media->SetPausedByModal(paused); });

  DocViewHost dv_host{
      .content_width = [this] { return ContentWidth(); },
      .pane_rows = [this] { return PaneRows(); },
      .is_focused =
          [this] {
            return !prompt_open && modals->Empty() &&
                   (!undo_tree || !undo_tree->IsOpen());
          },
      .tr = [this](TextKey k) { return TrStr(k); },
      .set_note = [this](std::string s) { transient_note = std::move(s); },
      .on_document_changed = [this] { ResyncScheduler(); },
      .on_open_file_editor =
          [this](const std::filesystem::path& path, int line, int col) {
            OpenFileInEditor(path, line, col);
          },
      .on_open_media =
          [this](const std::filesystem::path& path, const std::string& mime) {
            OpenMediaModal(path, mime);
          },
      .on_prompt_create_cwd =
          [this](const std::filesystem::path& path) {
            OpenCwdConfirmModal(path);
          },
      .on_session_dir_changed =
          [this](const std::filesystem::path& new_dir) {
            media->ResetBaseDir(new_dir, dv->ViewModel());
          },
      .startup_cwd = startup_cwd,
      .kitty_active = kitty_active,
  };
  dv = std::make_unique<DocViewController>(doc, options, std::move(dv_host));
  dv->SetLastDiskContent(initial_disk, initial_clean);
  dv->SyncDirtyWithDisk();
  media->AttachToOrgView(dv->ViewModel());

  LlmBridgeHost llm_host{
      .on_wakeup = post_wakeup,
      .tr = [this](TextKey k) { return TrStr(k); },
      .current_lang = [this] { return ui_lang; },
      .set_note = [this](std::string s) { transient_note = std::move(s); },
      .on_resync_scheduler = [this] { ResyncScheduler(); },
  };
  llm = std::make_unique<LlmBridge>(*dv, std::move(llm_host));
  if (options.dangerous_mode) {
    llm->SetDangerousMode(true);
  }

  UndoTreePaneHost undo_host{
      .history = [this]() -> org::DocHistory& { return dv->History(); },
      .lang = [this] { return ui_lang; },
      .tr = [this](TextKey k) { return TrStr(k); },
      .on_preview_node = [this](org::UndoNodeId id) {
        dv->PreviewHistoryNode(id);
      },
      .on_restore_entry = [this](org::DocSnapshot snap) {
        dv->RestoreDocSnapshot(std::move(snap));
      },
      .set_note = [this](std::string s) { transient_note = std::move(s); },
      .on_closed =
          [this](bool restore_edit) {
            dv->MarkHistoryDirty();
            if (restore_edit) {
              dv->SetEditMode(true);
              dv->SyncInlineEditToCursor(dv->EditModeCol());
            }
            PumpBackgroundEvents();
          },
  };
  undo_tree = std::make_unique<UndoTreePane>(std::move(undo_host));

  if (!options.file_path.empty()) {
    const std::string init_title(
        doc.GetFileKeyword("TITLE").value_or(options.display_name));
    RecordRecentSession(options.file_path, init_title,
                        dv->EffectiveCwd().string());
  }

  dv->LoadIntoView(/*use_initial_collapsed=*/true);
  if (!dv->Segments().empty()) {
    dv->JumpToNode(dv->Segments().front().node_id);
  }
  dv->LoadPersistentUndoTree();
  llm->RefreshFooterBadges();

  InitPromptInput();
}

ViewerApp::Impl::~Impl() { Shutdown(); }

void ViewerApp::Impl::CancelActiveMouseDrags() {
  dragging_scrollbar = false;
  scroll_capture.reset();
  dragging_edit_selection = false;
  edit_drag_capture.reset();
  if (dv) {
    dv->ViewModel().ClearViewSelection();
  }
}

void ViewerApp::Impl::Shutdown() {
  if (shut_down) {
    return;
  }
  shut_down = true;
  if (undo_tree && undo_tree->IsOpen()) {
    undo_tree->CommitAndClose();
  }
  if (llm) llm->Shutdown();
  if (dv) {
    dv->SavePersistentUndoTree();
  }
  if (timers) timers->Stop();
  if (modals) modals->Clear();
  if (editor) editor->Shutdown();
  if (dv) dv->ViewModel().SetMediaHooks({});
  if (media) media->Shutdown();
  if (kitty_active) {
    ftxui::KittyDeleteAllImages();
  }
}

void ViewerApp::Impl::PostWakeup() {
  if (!wakeup_pending.exchange(true, std::memory_order_acq_rel)) {
    screen.Post(ftxui::Event::Custom);
  }
}

void ViewerApp::Impl::ResyncScheduler() {
  if (!timers) return;
  timers->SetNextScheduledWakeup(
      org::NextScheduledWakeup(doc, std::chrono::system_clock::now()));
}

ftxui::Dimensions ViewerApp::Impl::TermSize() const {
  const ftxui::Dimensions sz = ftxui::Terminal::Size();
  return {
      sz.dimx > 0 ? sz.dimx : std::max(1, screen.dimx()),
      sz.dimy > 0 ? sz.dimy : std::max(1, screen.dimy()),
  };
}

bool ViewerApp::Impl::ShowFilterFooter() const {
  return dv->FilterActive() &&
         !(prompt_open && prompt_mode == PromptMode::Filter);
}

bool ViewerApp::Impl::ShowFooterNote() const {
  return dv->EditMode() || dv->ViewModel().IsEditing() ||
         dv->ExternalConflict() || editor->IsBabelRunning() ||
         llm->ActiveCount() > 0 || llm->EffectivePlanMode() ||
         llm->EffectiveDangerousMode() || !transient_note.empty() ||
         !dv->NarrowRootId().empty() || ShowFilterFooter() ||
         !llm->ScheduleFooterBadge().empty() ||
         !llm->ContextFooterBadge().empty() ||
         (options.debug_keys && !last_key_debug.empty());
}

int ViewerApp::Impl::PaneRows() const {
  const int reserved = (prompt_open ? 1 : 0) + (ShowFooterNote() ? 1 : 0);
  return std::max(1, TermSize().dimy - reserved);
}

void ViewerApp::Impl::SyncCaretBlink(bool reset_phase) {
  const bool need_blink =
      !modals->BlocksCaretBlink() &&
      (prompt_open || (dv->EditMode() && dv->ViewModel().IsEditing()));
  timers->SetCaretBlinkActive(need_blink, reset_phase);
}

void ViewerApp::Impl::InitPromptInput() {
  ftxui::InputOption opt;
  opt.multiline = false;
  opt.placeholder = "";
  opt.cursor_position = &prompt_cursor;
  opt.transform = [](ftxui::InputState s) { return s.element; };
  opt.on_change = [this] {
    if (prompt_mode == PromptMode::Filter) {
      dv->ApplySparseFilter(prompt_buf, /*jump_first=*/true);
    } else if (prompt_mode == PromptMode::Search) {
      dv->UpdateSearch(prompt_buf, /*jump_first=*/true);
    }
  };
  prompt_input = ftxui::Input(&prompt_buf, std::move(opt));
  prompt_maybe = ftxui::Maybe(prompt_input, &prompt_open);
}

void ViewerApp::Impl::OpenPrompt(PromptMode mode, std::string initial) {
  CancelActiveMouseDrags();
  prompt_mode = mode;
  prompt_open = true;
  prompt_buf = std::move(initial);
  prompt_cursor = static_cast<int>(prompt_buf.size());
  prompt_input->TakeFocus();
  SyncCaretBlink(/*reset_phase=*/true);
}

void ViewerApp::Impl::ClosePrompt() {
  prompt_mode = PromptMode::None;
  prompt_open = false;
  prompt_buf.clear();
  prompt_cursor = 0;
  prompt_target_id.clear();
  prompt_merge_ids.clear();
  SyncCaretBlink(/*reset_phase=*/false);
}

void ViewerApp::Impl::ToggleUndoTree() {
  if (!undo_tree) {
    return;
  }
  if (undo_tree->IsOpen()) {
    undo_tree->CommitAndClose();
    return;
  }
  if (llm->ActiveCount() > 0 || editor->IsBabelRunning()) {
    transient_note = TrStr(TextKey::NoteCancelRunningLlm);
    return;
  }
  CancelActiveMouseDrags();
  const bool was_edit = dv->EditMode();
  if (was_edit || dv->ViewModel().IsEditing()) {
    dv->CommitInlineEdit();
    dv->SetEditMode(false);
  }
  dv->FlushPendingCheckboxTx();
  undo_tree->Open(dv->CaptureDocSnapshot(), was_edit, PaneRows());
}

// Drains all async/background queues strictly outside Render().
void ViewerApp::Impl::PumpBackgroundEvents() {
  if (editor->IsEditorExitPending()) {
    if (auto commit = editor->ReapEditorIfDone()) {
      dv->ApplyExternalEditorCommit(*commit);
    }
    modals->PruneClosed();
  }
  const bool undo_open = undo_tree && undo_tree->IsOpen();
  const bool allow_mutate = !dv->ViewModel().IsEditing() &&
                            !dv->ViewModel().IsViewSelecting() &&
                            !modals->BlocksBackgroundDrains() && !undo_open;
  if (auto done = editor->ReapBabelIfDone(allow_mutate)) {
    dv->ApplyBabelCompleted(*done);
  }
  llm->DrainUpdates(allow_mutate);
  llm->DrainOrgMutations(allow_mutate);
  llm->DrainSubagentSpawns(allow_mutate);

  const bool allow_schedule =
      allow_mutate && !dv->EditMode() && !prompt_open && modals->Empty();
  llm->DrainDueSchedules(allow_schedule);

  if (media->PumpPendingFrames()) {
    dv->ViewModel().InvalidateLayout();
  }

  SyncWorkerInteractiveModals();
  llm->RefreshFooterBadges();
  SyncCaretBlink(/*reset_phase=*/false);
}

// 100% pure Render(): zero mutations, zero background drains, zero I/O.
ftxui::Element ViewerApp::Impl::RenderFrame() {
  using namespace ftxui;
  const bool need_blink =
      !modals->BlocksCaretBlink() &&
      (prompt_open || (dv->EditMode() && dv->ViewModel().IsEditing()));
  const bool caret_on = !need_blink || timers->CaretVisible();
  dv->ViewModel().SetCaretVisible(caret_on);

  const Dimensions sz = TermSize();
  const int cw = ContentWidth();
  const int vp = PaneRows();

  Element body = dv->ViewComponent()->Render() | xflex | yflex_grow;
  const int total_rows = dv->ViewModel().TotalVisualRows(cw);
  Element scrollbar = MakeScrollbar(total_rows, vp, dv->ViewModel().ScrollY(),
                                    dragging_scrollbar, &scrollbar_box);

  Element main_area = hbox({
      text(" "),
      std::move(body),
      text(" "),
      std::move(scrollbar),
  });

  Element center = std::move(main_area) | flex;
  if (undo_tree && undo_tree->IsOpen()) {
    const int pw = undo_tree->PreferredWidth(sz.dimx);
    center = hbox({
                 std::move(center),
                 separatorLight() | dim,
                 undo_tree->Render(pw, vp),
             }) |
             flex;
  }

  Elements stack = {std::move(center)};
  if (prompt_open) {
    std::string count;
    if (prompt_mode == PromptMode::Search && !dv->SearchQuery().empty()) {
      count = std::to_string(dv->SearchIdx() >= 0 ? dv->SearchIdx() + 1 : 0) +
              "/" + std::to_string(dv->SearchHits().size()) + " ";
    } else if (prompt_mode == PromptMode::Filter &&
               !org::ParseSparseQuery(prompt_buf).Empty()) {
      count = std::to_string(dv->FilterIdx() >= 0 ? dv->FilterIdx() + 1 : 0) +
              "/" + std::to_string(dv->FilterMatchIds().size()) + " ";
    }
    stack.push_back(MakePromptBar(PromptBarState{
        .prefix = " " + std::string(PromptPrefix(prompt_mode)),
        .text = prompt_buf,
        .cursor_pos = prompt_cursor,
        .right_count = std::move(count),
        .term_cols = sz.dimx,
        .caret_visible = caret_on,
    }));
  }
  if (ShowFooterNote()) {
    stack.push_back(MakeStatusFooter(BuildFooterState()));
  }
  return modals->Render(vbox(std::move(stack)), sz.dimx, sz.dimy);
}

FooterState ViewerApp::Impl::BuildFooterState() const {
  FooterState st;
  if (dv->EditMode()) {
    st.left_note = TrStr(dv->ViewModel().IsEditing()
                             ? TextKey::FooterEdit
                             : TextKey::FooterEditReadOnly);
    if (!transient_note.empty()) {
      st.left_note += "  ·  " + transient_note;
    }
  } else if (dv->ExternalConflict()) {
    st.left_note = TrStr(TextKey::FooterDiskChanged);
  } else if (editor->IsBabelRunning()) {
    st.left_note = TrStr(TextKey::FooterRunningWord) + " " +
                   editor->BabelLanguage() + "  Ctrl+R " +
                   TrStr(TextKey::FooterCancelWord);
  } else if (llm->ActiveCount() > 0) {
    st.left_note = TrStr(TextKey::FooterRunningWord) + " (" +
                   std::to_string(llm->ActiveCount()) + ")  Ctrl+G " +
                   TrStr(TextKey::FooterCancelWord);
  } else if (!transient_note.empty()) {
    st.left_note = transient_note;
  } else {
    if (!dv->NarrowRootId().empty()) {
      st.left_note = TrStr(ShowFilterFooter() ? TextKey::FooterNarrow
                                              : TextKey::FooterNarrowHint);
    }
    if (ShowFilterFooter()) {
      if (!st.left_note.empty()) st.left_note += "  ";
      st.left_note +=
          TrStr(TextKey::FooterFilter) + " " + dv->FilterQuery() + "  " +
          std::to_string(dv->FilterIdx() >= 0 ? dv->FilterIdx() + 1 : 0) +
          "/" + std::to_string(dv->FilterMatchIds().size());
    }
  }

  auto append_right = [&](std::string_view part) {
    if (part.empty()) return;
    if (!st.right_note.empty()) st.right_note += "  ";
    st.right_note.append(part);
  };
  if (llm->EffectivePlanMode()) {
    append_right(TrStr(TextKey::FooterPlanMode));
  } else if (llm->EffectiveDangerousMode()) {
    st.right_alert = TrStr(TextKey::FooterDangerousMode);
  }
  append_right(llm->ContextFooterBadge());
  append_right(llm->ScheduleFooterBadge());
  if (options.debug_keys) append_right(last_key_debug);
  return st;
}

void ViewerApp::Impl::ScrollFromMouseY(int mouse_y) {
  const int vp = PaneRows();
  const int cw = ContentWidth();
  const int total = dv->ViewModel().TotalVisualRows(cw);
  if (total <= vp) {
    dv->ViewModel().SetScrollY(0, cw, vp);
    return;
  }
  const int rel = std::clamp(mouse_y - scrollbar_box.y_min, 0, vp - 1);
  const int max_scroll = total - vp;
  const int target = (vp > 1) ? (rel * max_scroll) / (vp - 1) : 0;
  dv->ViewModel().SetScrollY(target, cw, vp);
}

int ViewerApp::Impl::Run() {
  auto root_children =
      ftxui::Container::Vertical({prompt_maybe, editor->EditorSlot()});
  auto root_renderer =
      ftxui::Renderer(root_children, [this] { return RenderFrame(); });
  auto app = ftxui::CatchEvent(
      root_renderer, [this](ftxui::Event ev) { return HandleEvent(ev); });

  struct ModifyOtherKeysGuard {
    bool active = false;
    ~ModifyOtherKeysGuard() {
      if (active) {
        constexpr const char kDisableModifyOtherKeys[] = "\x1b[>4m";
        (void)::write(STDOUT_FILENO, kDisableModifyOtherKeys,
                      sizeof(kDisableModifyOtherKeys) - 1);
      }
    }
  } mok_guard;

  if (::isatty(STDOUT_FILENO)) {
    mok_guard.active = true;
    screen.Post([] {
      constexpr const char kEnableModifyOtherKeys[] = "\x1b[>4;1m";
      (void)::write(STDOUT_FILENO, kEnableModifyOtherKeys,
                    sizeof(kEnableModifyOtherKeys) - 1);
    });
  }
  screen.Loop(app);
  Shutdown();
  return 0;
}

ViewerApp::ViewerApp(org::OrgDocument& doc, const ViewerOptions& options)
    : impl_(std::make_unique<Impl>(doc, options)) {}

ViewerApp::~ViewerApp() = default;
ViewerApp::ViewerApp(ViewerApp&&) noexcept = default;
ViewerApp& ViewerApp::operator=(ViewerApp&&) noexcept = default;

int ViewerApp::Run() { return impl_ ? impl_->Run() : 1; }

int RunViewer(org::OrgDocument& doc, const ViewerOptions& options) {
  ViewerApp app(doc, options);
  return app.Run();
}

}  // namespace orgness::ui
