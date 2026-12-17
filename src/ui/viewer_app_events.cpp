#include "ui/viewer_app_internal.hpp"

#include "ftxui-kitty/component/mouse.hpp"
#include "util/log.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <ranges>
#include <utility>

namespace orgness::ui {

void ViewerApp::Impl::HandlePasteClipboardPng() {
  auto& org_view = dv->ViewModel();
  if (options.file_path.empty()) {
    transient_note = TrStr(TextKey::NoteNoFilePath);
    return;
  }
  const bool editing_now = dv->EditMode() && org_view.IsEditing();
  const std::string target =
      editing_now ? dv->InlineEditNodeId() : dv->ActiveNodeId();
  if (!editing_now && !target.empty() && org::IsNodeReadOnly(doc, target)) {
    transient_note = TrStr(TextKey::NoteReadOnly);
    return;
  }
  const std::string png = ReadClipboardPng();
  const auto attached =
      org::WriteClipboardPngToArtifacts(options.file_path, png);
  if (!attached.error.empty()) {
    transient_note = attached.error;
    return;
  }
  const std::string link = "[[" + attached.relative_link + "]]";
  if (editing_now) {
    org_view.InsertTextAtCaret(link, ContentWidth(), PaneRows());
    dv->SetEditModeCol(org_view.CaretVisualColumn());
    return;
  }
  const auto folded = dv->SnapshotFoldedNodeIds();
  org::DocSnapshot before = dv->CaptureDocSnapshot();
  const std::string nid = org::AppendNodeLine(doc, target, link);
  if (!nid.empty()) {
    dv->RecordEdit(std::move(before), org::EditKind::Attach, "paste png");
    dv->SetDirty(true);
    if (dv->ThreadMode()) dv->SetThreadMode(true, nid);
    dv->LoadIntoView(false, folded);
    if (const auto* seg = dv->FindSegment(nid)) {
      const uint32_t end_byte = static_cast<uint32_t>(
          seg->view_start + (seg->length > 0 ? seg->length - 1 : 0));
      org_view.RevealAndJumpToByte(end_byte, ContentWidth(), PaneRows());
    }
    if (dv->EditMode()) {
      dv->SyncInlineEditToCursor(dv->EditModeCol());
    }
  }
}

void ViewerApp::Impl::CommitPromptValue(
    PromptMode mode,
    const std::string& value,
    const std::string& target,
    const std::vector<std::string>& merge_ids) {
  const auto folded = dv->SnapshotFoldedNodeIds();
  org::DocSnapshot before = dv->CaptureDocSnapshot();
  if (mode == PromptMode::Merge) {
    const std::string id = org::AddMergeNode(doc, merge_ids, value);
    if (!id.empty()) {
      dv->RecordEdit(std::move(before), org::EditKind::Merge,
                     TruncateDisplayCols(value, 28));
      dv->SetDirty(true);
      dv->MarkedIds().clear();
      auto next_folded = folded;
      dv->SetThreadMode(false);
      if (!dv->NarrowRootId().empty()) {
        next_folded = dv->MergeFoldedForWiden();
        dv->ClearNarrow();
      }
      dv->LoadIntoView(false, next_folded);
      dv->JumpToNode(id);
    }
  } else if (mode == PromptMode::Rename) {
    if (org::RenameNode(doc, target, value)) {
      dv->RecordEdit(std::move(before), org::EditKind::Rename,
                     TruncateDisplayCols(value, 28));
      dv->SetDirty(true);
      dv->LoadIntoView(false, folded);
      dv->JumpToNode(target);
    }
  } else if (mode == PromptMode::Attach) {
    const auto attached = org::AttachFileToArtifacts(options.file_path, value);
    if (!attached.error.empty()) {
      transient_note = attached.error;
    } else {
      const std::string link_line = "[[" + attached.relative_link + "]]";
      const std::string nid = org::AppendNodeLine(doc, target, link_line);
      if (!nid.empty()) {
        dv->RecordEdit(
            std::move(before), org::EditKind::Attach,
            TruncateDisplayCols(
                std::filesystem::path(value).filename().string(), 28));
        dv->SetDirty(true);
        if (dv->ThreadMode()) dv->SetThreadMode(true, nid);
        dv->LoadIntoView(false, folded);
        if (const auto* seg = dv->FindSegment(nid)) {
          const uint32_t end_byte = static_cast<uint32_t>(
              seg->view_start + (seg->length > 0 ? seg->length - 1 : 0));
          dv->ViewModel().RevealAndJumpToByte(end_byte, ContentWidth(),
                                              PaneRows());
        }
      }
    }
  } else if (mode == PromptMode::Property) {
    const size_t eq = value.find('=');
    if (eq == std::string::npos) {
      transient_note = TrStr(TextKey::NotePropertyHint);
    } else {
      const std::string key(
          util::TrimWs(std::string_view(value).substr(0, eq)));
      const std::string val(
          util::TrimWs(std::string_view(value).substr(eq + 1)));
      if (key.empty() || util::EqualsIgnoreCaseAscii(key, "ID")) {
        transient_note = TrStr(TextKey::NoteInvalidPropertyKey);
      } else {
        const bool changed =
            val.empty()
                ? org::RemoveNodeProperty(doc, target, key)
                : org::UpsertNodeProperties(doc, target, {{key, val}});
        if (changed) {
          dv->RecordEdit(std::move(before), org::EditKind::PropertyEdit, key);
          dv->SetDirty(true);
          dv->LoadIntoView(false, folded);
          dv->JumpToNode(target);
        }
      }
    }
  }
}

bool ViewerApp::Impl::HandlePromptEvent(const ftxui::Event& event) {
  using namespace ftxui;
  if (event == Event::Escape) {
    if (prompt_mode == PromptMode::Filter) {
      const bool was = filter_was_active;
      const std::string prev = filter_prev_query;
      ClosePrompt();
      dv->CancelSparseFilterPrompt(was, prev);
      return true;
    }
    if (prompt_mode == PromptMode::Search) {
      dv->ClearSearch();
    }
    ClosePrompt();
    return true;
  }
  if (prompt_mode == PromptMode::Filter) {
    if (event == Event::Return) {
      const std::string q = prompt_buf;
      ClosePrompt();
      dv->CommitSparseFilter(q);
      return true;
    }
    return prompt_input->OnEvent(event);
  }
  if (prompt_mode == PromptMode::Search) {
    if ((event == Event::Return || IsAltReturn(event)) &&
        !dv->SearchHits().empty()) {
      dv->StepSearchHit(IsAltReturn(event) ? -1 : 1);
      return true;
    }
    return prompt_input->OnEvent(event);
  }
  if (event == Event::Return) {
    const std::string value = prompt_buf;
    const PromptMode mode = prompt_mode;
    const std::string target = prompt_target_id;
    const auto merge_ids = prompt_merge_ids;
    ClosePrompt();
    if (HasNonWhitespace(value)) {
      CommitPromptValue(mode, value, target, merge_ids);
    }
    return true;
  }
  return prompt_input->OnEvent(event);
}

bool ViewerApp::Impl::HandleMouseEvent(ftxui::Event event) {
  using namespace ftxui;
  const auto& m = event.mouse();
  auto& org_view = dv->ViewModel();
  if (dragging_edit_selection) {
    if (m.motion == Mouse::Released || !org_view.IsEditing() ||
        (m.motion == Mouse::Moved && m.button == Mouse::None)) {
      dragging_edit_selection = false;
      edit_drag_capture.reset();
    } else if (m.button == Mouse::WheelUp || m.button == Mouse::WheelDown) {
      const int clamped_y = std::clamp(m.y, 0, std::max(0, PaneRows() - 1));
      org_view.ScrollBy(m.button == Mouse::WheelUp ? -3 : 3, ContentWidth(),
                        PaneRows());
      org_view.MoveCaretToVisualPos(org_view.ScrollY() + clamped_y, m.x - 1,
                                    ContentWidth(),
                                    /*extend_selection=*/true,
                                    /*clamp_to_edit=*/true);
      dv->SetEditModeCol(org_view.CaretVisualColumn());
    } else if (m.motion == Mouse::Moved) {
      const int clamped_y = std::clamp(m.y, 0, std::max(0, PaneRows() - 1));
      org_view.MoveCaretToVisualPos(org_view.ScrollY() + clamped_y, m.x - 1,
                                    ContentWidth(),
                                    /*extend_selection=*/true,
                                    /*clamp_to_edit=*/true);
      dv->SetEditModeCol(org_view.CaretVisualColumn());
    }
    return true;
  }
  if (dragging_scrollbar) {
    if (m.motion == Mouse::Released ||
        (m.motion == Mouse::Moved && m.button == Mouse::None)) {
      dragging_scrollbar = false;
      scroll_capture.reset();
    } else {
      ScrollFromMouseY(m.y);
    }
    return true;
  }
  if (org_view.IsViewSelecting()) {
    const bool handled = dv->ViewComponent()->OnEvent(event);
    if (!org_view.IsViewSelecting()) {
      PumpBackgroundEvents();
    }
    return handled;
  }
  if (m.button == Mouse::Left && m.motion == Mouse::Pressed &&
      HitBox(scrollbar_box, m.x, m.y)) {
    dragging_scrollbar = true;
    scroll_capture = screen.CaptureMouse();
    ScrollFromMouseY(m.y);
    return true;
  }
  if (m.button == Mouse::WheelUp) {
    org_view.ScrollBy(-3, ContentWidth(), PaneRows());
    return true;
  }
  if (m.button == Mouse::WheelDown) {
    org_view.ScrollBy(3, ContentWidth(), PaneRows());
    return true;
  }
  if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
    transient_note.clear();
    if (dv->EditMode()) {
      if (org_view.IsEditing()) {
        if (dv->ViewComponent()->OnEvent(event)) {
          dv->SetEditModeCol(org_view.CaretVisualColumn());
          dragging_edit_selection = true;
          edit_drag_capture = screen.CaptureMouse();
          return true;
        }
        dv->CommitInlineEdit();
      }
      if (modals->Empty() && m.x >= 1 && m.y >= 0 && m.y < PaneRows() &&
          dv->TryBeginInlineEditAtVisualPos(org_view.ScrollY() + m.y,
                                            m.x - 1)) {
        dragging_edit_selection = true;
        edit_drag_capture = screen.CaptureMouse();
        return true;
      }
      // Clicked a read-only row or folded heading in Edit Mode: fall through
      // to OrgView's tmux-style drag selection and click handling.
    }
  }
  return dv->ViewComponent()->OnEvent(event);
}

bool ViewerApp::Impl::HandleEditModeEvent(const ftxui::Event& event) {
  using namespace ftxui;
  auto& org_view = dv->ViewModel();
  const int cw = ContentWidth();
  const int vp = PaneRows();

  if (event == Event::Escape) {
    if (org_view.HasCompletionPopup()) {
      org_view.DismissCompletion();
      return true;
    }
    if (org_view.HasSelection()) {
      org_view.ClearSelection();
      return true;
    }
    dragging_edit_selection = false;
    edit_drag_capture.reset();
    dv->SetEditMode(false);
    dv->CommitInlineEdit();
    PumpBackgroundEvents();
    return true;
  }
  if (IsSendPromptEvent(event)) {
    const std::string nid =
        org_view.IsEditing() ? dv->InlineEditNodeId() : dv->ActiveNodeId();
    util::Log().debug("send key in edit_mode nid='{}' preamble={}", nid,
                      dv->InlineEditPreamble());
    dragging_edit_selection = false;
    edit_drag_capture.reset();
    dv->SetEditMode(false);
    dv->CommitInlineEdit();
    if (!nid.empty() && doc.Find(nid)) {
      llm->LaunchFrom(nid, {});
    }
    PumpBackgroundEvents();
    return true;
  }
  if (event == Event::CtrlS) {
    dragging_edit_selection = false;
    edit_drag_capture.reset();
    dv->SetEditMode(false);
    dv->CommitInlineEdit();
    dv->SaveDocument(/*force=*/false);
    PumpBackgroundEvents();
    return true;
  }
  if (event == Event::CtrlC ||
      (event == Event::AltC && org_view.IsEditing())) {
    const std::string copied =
        org_view.IsEditing()
            ? org_view.CopySelectionOrLine()
            : std::string(
                  org_view.Snapshot().LineText(org_view.CursorSourceLine()));
    if (!copied.empty()) {
      dv->InternalClipboard() = copied;
      WriteClipboardText(copied);
    }
    return true;
  }
  if (event == Event::CtrlX && org_view.IsEditing()) {
    const std::string cut = org_view.CutSelectionOrLine(cw, vp);
    if (!cut.empty()) {
      dv->InternalClipboard() = cut;
      WriteClipboardText(cut);
    }
    dv->SetEditModeCol(org_view.CaretVisualColumn());
    return true;
  }
  if (event == Event::CtrlV && org_view.IsEditing()) {
    const std::string clip = ReadClipboardText(dv->InternalClipboard());
    if (!clip.empty()) {
      org_view.InsertTextAtCaret(clip, cw, vp);
      dv->SetEditModeCol(org_view.CaretVisualColumn());
    }
    return true;
  }
  if (event == Event::AltP || IsAltLetter(event, 'p')) {
    HandlePasteClipboardPng();
    return true;
  }
  if (event == Event::AltZ || IsAltLetter(event, 'z')) {
    ToggleUndoTree();
    return true;
  }
  if (event == Event::CtrlG && llm->ActiveCount() > 0) {
    return llm->CancelAtCursor();
  }
  if (event == Event::AltE) {
    const bool was_pre = org_view.IsEditing() ? dv->InlineEditPreamble()
                                              : dv->CursorInPreamble();
    const std::string nid =
        org_view.IsEditing() ? dv->InlineEditNodeId() : dv->ActiveNodeId();
    dv->CommitInlineEdit();
    OpenNodeExternalEditor(nid, was_pre);
    return true;
  }
  if (org_view.IsEditing()) {
    if (org_view.HandleEditEvent(event, cw, vp) && event != Event::ArrowUp &&
        event != Event::ArrowDown && event != Event::PageUp &&
        event != Event::PageDown) {
      dv->SetEditModeCol(org_view.CaretVisualColumn());
    }
    return true;
  }

  // Suspended edit_mode over read-only/header/gap lines.
  const int page = std::max(1, vp - 2);
  auto move_and_sync = [&](auto&& fn) {
    fn();
    dv->SyncInlineEditToCursor(dv->EditModeCol());
  };
  if (event == Event::ArrowUp) {
    move_and_sync([&] { org_view.MoveCursor(-1, cw, vp); });
    return true;
  }
  if (event == Event::ArrowDown) {
    move_and_sync([&] { org_view.MoveCursor(1, cw, vp); });
    return true;
  }
  if (event == Event::ArrowUpCtrl) {
    move_and_sync([&] { org_view.MoveToAdjacentBlankLine(-1, cw, vp); });
    return true;
  }
  if (event == Event::ArrowDownCtrl) {
    move_and_sync([&] { org_view.MoveToAdjacentBlankLine(1, cw, vp); });
    return true;
  }
  if (event == Event::PageUp) {
    move_and_sync([&] { org_view.PageMove(-page, cw, vp); });
    return true;
  }
  if (event == Event::PageDown) {
    move_and_sync([&] { org_view.PageMove(page, cw, vp); });
    return true;
  }
  if (event == Event::Home) {
    move_and_sync([&] { org_view.JumpTop(); });
    return true;
  }
  if (event == Event::End) {
    move_and_sync([&] { org_view.JumpBottom(cw, vp); });
    return true;
  }
  if (IsCtrlLetter(event, 'z')) {
    dv->Undo(llm->ActiveCount() > 0);
    if (dv->EditMode()) {
      dv->SyncInlineEditToCursor(dv->EditModeCol());
    }
    return true;
  }
  if (IsCtrlLetter(event, 'u')) {
    dv->Redo(llm->ActiveCount() > 0);
    if (dv->EditMode()) {
      dv->SyncInlineEditToCursor(dv->EditModeCol());
    }
    return true;
  }
  if (event == Event::Character('i') || event == Event::Character('e')) {
    dv->BeginInlineEdit();
    return true;
  }
  if (event == Event::Character(' ')) {
    const int line = org_view.CursorSourceLine();
    if (org_view.CheckboxAtLine(line).has_value()) {
      dv->ToggleCheckboxAtCursor();
    } else if (org_view.IsAnimatedMediaAtLine(line, cw)) {
      org_view.TogglePlayMediaAtCursor();
    }
    return true;
  }
  if (event == Event::ArrowLeft) {
    dv->StepArrowLeft();
    return true;
  }
  if (event == Event::ArrowRight) {
    dv->StepArrowRight();
    return true;
  }
  if ((event == Event::AltC || event == Event::Character('y')) &&
      dv->TryCopySelectedUrl()) {
    return true;
  }
  if (event == Event::Tab || event == Event::Return || event == Event::AltC ||
      event == Event::Character('y') || event == Event::Character('m') ||
      event == Event::Character('[') || event == Event::Character(']')) {
    dv->ViewComponent()->OnEvent(event);
    return true;
  }
  return true;
}

bool ViewerApp::Impl::HandleViewModeCommand(const ftxui::Event& event) {
  using namespace ftxui;
  if (event == Event::Character('?')) {
    OpenHelpModal();
    return true;
  }
  if (event == Event::CtrlF) {
    OpenPrompt(PromptMode::Search);
    return true;
  }
  if (event == Event::AltF) {
    if (dv->ThreadMode()) {
      transient_note = TrStr(TextKey::NoteExitThreadView);
      return true;
    }
    dv->BeginSparseFilterPrompt(filter_was_active, filter_prev_query);
    OpenPrompt(PromptMode::Filter, dv->FilterQuery());
    return true;
  }
  if (event == Event::Escape && dv->ViewModel().IsViewSelecting()) {
    const bool handled = dv->ViewComponent()->OnEvent(event);
    PumpBackgroundEvents();
    return handled;
  }
  if (dv->FilterActive()) {
    if (event == Event::Escape) {
      dv->ExitSparseFilter(/*restore_folds=*/true);
      return true;
    }
    if (event == Event::Character('n') || event == Event::Character('N')) {
      if (dv->StepSparseMatch(event == Event::Character('N') ? -1 : 1)) {
        return true;
      }
    }
  }
  if (IsSendPromptEvent(event)) {
    util::Log().debug("send key in view_mode nid='{}' preamble={}",
                      dv->ActiveNodeId(), dv->CursorInPreamble());
    llm->LaunchFrom(dv->ActiveNodeId(), {});
    return true;
  }
  if (event == Event::CtrlG) {
    return llm->CancelAtCursor();
  }
  if (event == Event::AltL) {
    const std::string cur = dv->ActiveNodeId();
    const auto* n = doc.Find(cur);
    if (!n || org::IsNodeReadOnly(doc, n->id)) {
      transient_note = TrStr(TextKey::NoteReadOnly);
      return true;
    }
    prompt_target_id = cur;
    OpenPrompt(PromptMode::Property);
    return true;
  }
  if (IsAltLetter(event, 's')) {
    if (dv->CursorInPreamble()) return true;
    const std::string cur = dv->ActiveNodeId();
    const auto* n = doc.Find(cur);
    if (!n || org::IsNodeReadOnly(doc, n->id)) {
      transient_note = TrStr(TextKey::NoteReadOnly);
      return true;
    }
    OpenScheduleModal(n->id);
    return true;
  }
  if (IsAltLetter(event, 'o')) {
    OpenAgendaModal();
    return true;
  }
  if (IsAltLetter(event, 't')) {
    OpenLanguageModal();
    return true;
  }
  if (IsAltLetter(event, 'g')) {
    OpenProfileModal();
    return true;
  }
  if (IsAltLetter(event, 'h')) {
    OpenSessionsModal();
    return true;
  }
  if (IsAltLetter(event, 'u')) {
    llm->TogglePlanMode();
    transient_note = TrStr(llm->PlanMode() ? TextKey::NotePlanModeOn
                                           : TextKey::NotePlanModeOff);
    return true;
  }
  if (IsAltLetter(event, 'y')) {
    llm->ToggleDangerousMode();
    transient_note = TrStr(llm->DangerousMode()
                               ? TextKey::NoteDangerousModeOn
                               : TextKey::NoteDangerousModeOff);
    return true;
  }
  if (IsAltLetter(event, 'r')) {
    TriggerRevertCheckpointsAtCursor();
    return true;
  }
  if (event == Event::CtrlN) {
    llm->StartNewUserDraft(/*as_branch=*/false);
    SyncCaretBlink(true);
    return true;
  }
  if (event == Event::CtrlB) {
    llm->StartNewUserDraft(/*as_branch=*/true);
    SyncCaretBlink(true);
    return true;
  }
  if (event == Event::AltM) {
    std::vector<std::string> sources = dv->MarkedIds();
    const std::string cur = dv->ActiveNodeId();
    if (sources.size() == 1 && !cur.empty() && sources.front() != cur) {
      sources.push_back(cur);
    }
    if (sources.size() < 2) {
      transient_note = TrStr(TextKey::NoteMarkTwoNodes);
      return true;
    }
    prompt_merge_ids = std::move(sources);
    OpenPrompt(PromptMode::Merge);
    return true;
  }
  if (event == Event::AltA) {
    if (options.file_path.empty()) {
      transient_note = TrStr(TextKey::NoteNoFilePath);
      return true;
    }
    const std::string target = dv->ActiveNodeId();
    if (!target.empty() && org::IsNodeReadOnly(doc, target)) {
      transient_note = TrStr(TextKey::NoteReadOnly);
      return true;
    }
    prompt_target_id = target;
    OpenPrompt(PromptMode::Attach);
    return true;
  }
  if (event == Event::AltP || IsAltLetter(event, 'p')) {
    HandlePasteClipboardPng();
    return true;
  }
  if (event == Event::AltZ || IsAltLetter(event, 'z')) {
    ToggleUndoTree();
    return true;
  }
  if (event == Event::AltI) {
    const bool next = !dv->ViewModel().InlineMediaEnabled();
    dv->ViewModel().SetInlineMediaEnabled(next);
    if (auto* mgr = media->InlineManager()) mgr->SetEnabled(next);
    transient_note =
        TrStr(next ? TextKey::NoteMediaOn : TextKey::NoteMediaOff);
    return true;
  }
  if (event == Event::Character('i') || event == Event::Character('e')) {
    dv->BeginInlineEdit();
    SyncCaretBlink(true);
    return true;
  }
  if (event == Event::AltE) {
    const bool in_pre = dv->CursorInPreamble();
    OpenNodeExternalEditor(in_pre ? std::string{} : dv->ActiveNodeId(), in_pre);
    return true;
  }
  if (event == Event::CtrlR) {
    TriggerBabelRunOrCancel();
    return true;
  }
  if (event == Event::Character('t')) {
    dv->CycleTodoAtCursor();
    return true;
  }
  if (event == Event::F2) {
    const std::string cur = dv->ActiveNodeId();
    if (const auto* n = doc.Find(cur)) {
      if (org::IsNodeReadOnly(doc, n->id)) {
        transient_note = TrStr(TextKey::NoteReadOnly);
        return true;
      }
      prompt_target_id = cur;
      OpenPrompt(PromptMode::Rename, n->title);
    }
    return true;
  }
  if (event == Event::AltX) {
    dv->ToggleTagAtCursor("noexport");
    return true;
  }
  if (event == Event::AltK) {
    dv->ToggleTagAtCursor("pin");
    return true;
  }
  if (IsAltLetter(event, 'd')) {
    dv->DeleteActiveSubtree(
        [this](std::string_view id) { return llm->IsRunning(id); });
    return true;
  }
  if (IsCtrlLetter(event, 'z')) {
    dv->Undo(llm->ActiveCount() > 0);
    return true;
  }
  if (IsCtrlLetter(event, 'u')) {
    dv->Redo(llm->ActiveCount() > 0);
    return true;
  }
  if (event == Event::CtrlS) {
    dv->SaveDocument(/*force=*/false);
    return true;
  }
  if (event == Event::AltW && dv->ExternalConflict()) {
    dv->SaveDocument(/*force=*/true);
    return true;
  }
  if (event == Event::AltV) {
    dv->ToggleThreadModeAtCursor();
    return true;
  }
  if (event == Event::AltN) {
    dv->ToggleNarrowAtCursor();
    return true;
  }
  if (event == Event::CtrlT) {
    dv->ToggleThinking();
    return true;
  }
  if (event == Event::CtrlP) {
    dv->ToggleProperties();
    return true;
  }
  return false;
}

bool ViewerApp::Impl::HandleViewModeEvent(const ftxui::Event& event) {
  using namespace ftxui;
  if (HandleViewModeCommand(event)) {
    return true;
  }

  auto& org_view = dv->ViewModel();
  const int cw = ContentWidth();
  const int vp = PaneRows();
  const int page = std::max(1, vp - 2);
  if (event == Event::PageUp) {
    org_view.PageMove(-page, cw, vp);
    return true;
  }
  if (event == Event::PageDown) {
    org_view.PageMove(page, cw, vp);
    return true;
  }
  if (event == Event::Home) {
    org_view.JumpTop();
    return true;
  }
  if (event == Event::End) {
    org_view.JumpBottom(cw, vp);
    return true;
  }

  const std::string& raw_in = event.input();
  const bool alt_up = (raw_in == "\x1b[1;3A" || raw_in == "\x1b\x1b[A");
  const bool alt_down = (raw_in == "\x1b[1;3B" || raw_in == "\x1b\x1b[B");
  const bool alt_left = (raw_in == "\x1b[1;3D" || raw_in == "\x1b\x1b[D");
  const bool alt_right = (raw_in == "\x1b[1;3C" || raw_in == "\x1b\x1b[C");
  if (alt_up || alt_down || alt_left || alt_right) {
    dv->MoveOrPromoteDemoteSubtree(alt_up ? -1 : (alt_down ? 1 : 0), alt_left,
                                   alt_right);
    return true;
  }
  if (event == Event::ArrowLeft) {
    dv->StepArrowLeft();
    return true;
  }
  if (event == Event::ArrowRight) {
    dv->StepArrowRight();
    return true;
  }
  if (event == Event::Character(' ')) {
    const int line = org_view.CursorSourceLine();
    if (org_view.CheckboxAtLine(line).has_value()) {
      return dv->ToggleCheckboxAtCursor();
    }
    if (org_view.IsAnimatedMediaAtLine(line, cw)) {
      return org_view.TogglePlayMediaAtCursor();
    }
    const std::string cur = dv->ActiveNodeId();
    if (!cur.empty()) {
      auto& marked = dv->MarkedIds();
      auto it = std::ranges::find(marked, cur);
      if (it != marked.end()) {
        marked.erase(it);
      } else {
        marked.push_back(cur);
      }
    }
    return true;
  }
  if (event == Event::CtrlO) {
    dv->PopJumpHistory();
    return true;
  }
  if ((event == Event::AltC || event == Event::Character('y')) &&
      dv->TryCopySelectedUrl()) {
    return true;
  }
  return dv->ViewComponent()->OnEvent(event);
}

bool ViewerApp::Impl::HandleEvent(ftxui::Event event) {
  using namespace ftxui;
  const bool was_editing = dv->ViewModel().IsEditing();
  struct EventScopePost {
    ViewerApp::Impl& self;
    bool was_editing = false;
    ~EventScopePost() {
      self.dv->FlushPendingCheckboxTx();
      const bool now_editing = self.dv->ViewModel().IsEditing();
      if (!was_editing && now_editing) {
        self.SyncCaretBlink(/*reset_phase=*/true);
      } else if (was_editing && !now_editing) {
        self.SyncCaretBlink(/*reset_phase=*/false);
      }
      self.llm->RefreshFooterBadges();
    }
  } scope_post{*this, was_editing};

  if (event == Event::Custom) {
    wakeup_pending.store(false, std::memory_order_release);
    PumpBackgroundEvents();
    return true;
  }

  // Embedded editor PTY wake must always reach the active terminal directly,
  // and while the editor is open it takes all non-Custom input.
  if (editor->IsEditorOpen()) {
    if (event.input() ==
        std::string_view("\x01ftxui-kitty-term-wake\x01", 23)) {
      if (auto term = editor->ActiveTerminal()) {
        term->OnEvent(std::move(event));
      }
      if (editor->IsEditorExitPending()) {
        PumpBackgroundEvents();
      }
      return true;
    }
    const bool handled = modals->OnEvent(std::move(event));
    if (editor->IsEditorExitPending()) {
      PumpBackgroundEvents();
    }
    return handled;
  }

  if (IsDebuggableKeyEvent(event)) {
    util::Log().debug(
        "key {} edit_mode={} editing={} prompt={} line={} node='{}' "
        "preamble={}",
        FormatKeyDebug(event), dv->EditMode(), dv->ViewModel().IsEditing(),
        static_cast<int>(prompt_mode), dv->ViewModel().CursorSourceLine(),
        dv->ActiveNodeId(), dv->CursorInPreamble());
    transient_note.clear();
    if (prompt_open || (dv->EditMode() && dv->ViewModel().IsEditing())) {
      SyncCaretBlink(/*reset_phase=*/true);
    }
    if (options.debug_keys) {
      last_key_debug = FormatKeyDebug(event);
      PostWakeup();
    }
  } else if (event.is_mouse() && event.mouse().motion == Mouse::Pressed &&
             (prompt_open ||
              (dv->EditMode() && dv->ViewModel().IsEditing()))) {
    SyncCaretBlink(/*reset_phase=*/true);
  }

  if (event == Event::CtrlQ || event == Event::F10) {
    if (undo_tree && undo_tree->IsOpen()) {
      undo_tree->CommitAndClose();
    }
    dv->CommitInlineEdit();
    dv->SetEditMode(false);
    screen.Exit();
    return true;
  }
  if (event == Event::CtrlC && !dv->EditMode()) {
    // Over an active overlay/prompt/selection, Ctrl+C cancels/closes the
    // overlay safely instead of killing the application or committing an
    // UndoTree preview.
    if (!modals->Empty()) {
      const size_t before_sz = modals->Size();
      const bool consumed = modals->OnEvent(Event::Escape);
      if (modals->Size() < before_sz) {
        PumpBackgroundEvents();
      } else {
        SyncCaretBlink(false);
      }
      return consumed;
    }
    if (prompt_open) {
      return HandlePromptEvent(Event::Escape);
    }
    if (undo_tree && undo_tree->IsOpen()) {
      undo_tree->AbortAndClose();
      return true;
    }
    if (dv->ViewModel().IsViewSelecting()) {
      dv->ViewModel().ClearViewSelection();
      PumpBackgroundEvents();
      return true;
    }
    dv->CommitInlineEdit();
    dv->SetEditMode(false);
    screen.Exit();
    return true;
  }

  // F1 toggles Help when no blocking approval/question/media/schedule modal
  // is active.
  if (event == Event::F1 && !modals->HasId("media") &&
      !modals->HasId("cwd_confirm") && !modals->HasId("approval") &&
      !modals->HasId("question") && !modals->HasId("schedule")) {
    if (modals->HasId("help")) {
      modals->CloseById("help");
      SyncCaretBlink(false);
    } else {
      OpenHelpModal();
    }
    return true;
  }

  if (!modals->Empty()) {
    if (dragging_scrollbar || dragging_edit_selection ||
        dv->ViewModel().IsViewSelecting()) {
      CancelActiveMouseDrags();
    }
    const size_t before_sz = modals->Size();
    const bool consumed = modals->OnEvent(std::move(event));
    if (modals->Size() < before_sz) {
      PumpBackgroundEvents();
    } else {
      SyncCaretBlink(false);
    }
    return consumed;
  }

  if (prompt_open) {
    return HandlePromptEvent(event);
  }
  if (undo_tree && undo_tree->IsOpen()) {
    const int pw = undo_tree->PreferredWidth(TermSize().dimx);
    const int vp = PaneRows();
    if (event.is_mouse()) {
      const auto& m = event.mouse();
      if (undo_tree->ContainsPoint(m.x, m.y)) {
        return undo_tree->OnEvent(event, pw, vp);
      }
      if (m.button == Mouse::WheelUp) {
        dv->ViewModel().ScrollBy(-3, ContentWidth(), vp);
        return true;
      }
      if (m.button == Mouse::WheelDown) {
        dv->ViewModel().ScrollBy(3, ContentWidth(), vp);
        return true;
      }
      return true;
    }
    return undo_tree->OnEvent(event, pw, vp);
  }
  if (event.is_mouse()) {
    return HandleMouseEvent(event);
  }
  if (dv->EditMode()) {
    return HandleEditModeEvent(event);
  }
  return HandleViewModeEvent(event);
}

}  // namespace orgness::ui
