#include "ui/viewer_app_internal.hpp"

#include "org/parser.hpp"
#include "org/schedule.hpp"
#include "ui/modals/approval_question_modals.hpp"
#include "ui/modals/confirm_modals.hpp"
#include "ui/modals/help_agenda_modals.hpp"
#include "ui/modals/media_editor_modals.hpp"
#include "ui/modals/profile_lang_modals.hpp"
#include "ui/modals/schedule_modal.hpp"
#include "ui/modals/sessions_modal.hpp"
#include "ui/session_manager.hpp"
#include "util/babel.hpp"
#include "util/checkpoints.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <chrono>
#include <ranges>
#include <unordered_set>
#include <utility>

namespace orgness::ui {

void ViewerApp::Impl::OpenFileInEditor(const std::filesystem::path& path,
                                       int line,
                                       int col) {
  CancelActiveMouseDrags();
  modals->CloseById("media");
  editor->OpenFile(path, line, col);
  modals->Push(MakeEmbeddedEditorModal(*editor));
  SyncCaretBlink(false);
}

void ViewerApp::Impl::OpenNodeExternalEditor(const std::string& node_id,
                                             bool as_preamble) {
  std::string root_id;
  size_t consumed = 0;
  std::string initial;
  if (as_preamble) {
    initial = org::GetDocumentPreamble(doc);
  } else {
    const auto* n = doc.Find(node_id);
    if (!n) return;
    if (org::IsNodeReadOnly(doc, n->id)) {
      transient_note = TrStr(TextKey::NoteReadOnly);
      return;
    }
    root_id = n->id;
    consumed =
        dv->ThreadMode() ? 0 : org::LeadingEditableRawChildCount(doc, root_id);
    initial = org::GetNodeRawSubtreeBody(doc, root_id, consumed);
  }
  CancelActiveMouseDrags();
  modals->CloseById("media");
  if (auto res = editor->OpenTempNodeEditor(as_preamble, std::move(root_id),
                                            consumed, std::move(initial));
      !res) {
    transient_note = std::move(res.error());
    return;
  }
  modals->Push(MakeEmbeddedEditorModal(*editor));
  SyncCaretBlink(false);
}

void ViewerApp::Impl::OpenMediaModal(const std::filesystem::path& path,
                                     const std::string& mime) {
  CancelActiveMouseDrags();
  media->OpenFullscreen(path, mime);
  modals->Push(MakeFullscreenMediaModal(*media));
  SyncCaretBlink(false);
}

void ViewerApp::Impl::OpenCwdConfirmModal(
    const std::filesystem::path& target_path) {
  CancelActiveMouseDrags();
  modals->Push(MakeCwdConfirmModal(CwdConfirmSpec{
      .target_path = target_path,
      .lang = ui_lang,
      .on_decide =
          [this, target_path](bool do_create) {
            if (!do_create) {
              transient_note = TrStr(TextKey::NoteCwdNotCreated);
              return;
            }
            std::error_code mk_ec;
            std::filesystem::create_directories(target_path, mk_ec);
            if (mk_ec) {
              util::Log().warn("cwd mkdir failed path='{}' err='{}'",
                               target_path.string(), mk_ec.message());
              transient_note =
                  TruncateDisplayCols("mkdir failed: " + mk_ec.message(), 80);
            } else {
              util::Log().info("cwd created path='{}'", target_path.string());
              transient_note =
                  TruncateDisplayCols("created: " + target_path.string(), 80);
            }
          },
  }));
  SyncCaretBlink(false);
}

void ViewerApp::Impl::OpenHelpModal() {
  CancelActiveMouseDrags();
  modals->CloseById("agenda");
  modals->CloseById("language");
  modals->CloseById("profile");
  modals->CloseById("sessions");
  modals->CloseById("revert_confirm");
  modals->Push(MakeHelpModal(ui_lang));
  SyncCaretBlink(false);
}

void ViewerApp::Impl::OpenAgendaModal() {
  CancelActiveMouseDrags();
  modals->CloseById("help");
  const auto gcfg = llm->GetGlobalConfig();
  std::string src = BuildAgendaOrgSource(doc, std::chrono::system_clock::now(),
                                         ui_lang, &gcfg);
  modals->Push(MakeAgendaModal(
      std::move(src), [this](const std::string& target_id) {
        if (!doc.Find(target_id)) return;
        if (!dv->FindSegment(target_id)) {
          if (dv->FilterActive()) {
            dv->ExitSparseFilter(/*restore_folds=*/false);
          }
          dv->SetThreadMode(false);
          if (!dv->NarrowRootId().empty()) {
            const auto restored = dv->MergeFoldedForWiden();
            dv->ClearNarrow();
            dv->LoadIntoView(false, restored);
          } else {
            dv->LoadIntoView(false, dv->SnapshotFoldedNodeIds());
          }
        }
        dv->JumpToNodeTop(target_id);
      }));
  SyncCaretBlink(false);
}

void ViewerApp::Impl::OpenScheduleModal(const std::string& node_id) {
  const auto* n = doc.Find(node_id);
  if (!n) return;
  CancelActiveMouseDrags();
  modals->CloseById("help");
  modals->CloseById("agenda");
  const auto plan = org::ExtractNodePlanning(doc, *n);
  modals->Push(MakeScheduleModal(ScheduleModalSpec{
      .lang = ui_lang,
      .target_node_id = node_id,
      .existing_scheduled = plan.scheduled,
      .existing_deadline = plan.deadline,
      .on_commit =
          [this](const std::string& tid, int kind,
                 const std::optional<org::OrgTimestamp>& ts) {
            dv->CommitScheduleChange(tid, kind, ts);
          },
  }));
  SyncCaretBlink(false);
}

void ViewerApp::Impl::OpenLanguageModal() {
  CancelActiveMouseDrags();
  modals->CloseById("help");
  modals->CloseById("agenda");
  modals->CloseById("profile");
  modals->Push(MakeLanguageModal(ui_lang, [this](Lang next) {
    ui_lang = next;
    llm->InvalidateFooterCache();
    std::string err;
    if (!SaveLang(ui_lang, DefaultLangConfigPath(), &err)) {
      util::Log().warn("failed to save UI language: {}", err);
    }
    transient_note = TrStr(TextKey::NoteLangChanged);
  }));
  SyncCaretBlink(false);
}

void ViewerApp::Impl::OpenProfileModal() {
  CancelActiveMouseDrags();
  modals->CloseById("help");
  modals->CloseById("agenda");
  modals->CloseById("language");
  const auto gcfg = llm->GetGlobalConfig();
  std::string branch_id =
      dv->CursorInPreamble() ? std::string{} : dv->ActiveNodeId();
  std::string branch_prof;
  if (!branch_id.empty()) {
    const auto* n = doc.Find(branch_id);
    if (!n || org::IsNodeReadOnly(doc, branch_id)) {
      branch_id.clear();
    } else if (const auto p = org::GetProperty(*n, "PROFILE")) {
      branch_prof = std::string(*p);
    }
  }
  const std::string sess_prof(doc.GetFileKeyword("PROFILE").value_or(""));
  modals->Push(MakeProfileModal(ProfileModalSpec{
      .lang = ui_lang,
      .global_config = gcfg,
      .session_profile = sess_prof,
      .branch_target_id = std::move(branch_id),
      .branch_profile = std::move(branch_prof),
      .on_apply =
          [this](int scope, const std::string& tid,
                 const std::string& prof_name) {
            dv->ApplyProfileSelection(scope, tid, prof_name);
          },
  }));
  SyncCaretBlink(false);
}

void ViewerApp::Impl::OpenSessionsModal() {
  CancelActiveMouseDrags();
  modals->CloseById("help");
  modals->CloseById("agenda");
  modals->CloseById("language");
  modals->CloseById("profile");
  const auto gcfg = llm->GetGlobalConfig();
  const auto sdir = ResolveSessionsDir(gcfg);
  modals->Push(MakeSessionsModal(SessionsModalSpec{
      .lang = ui_lang,
      .current_file = options.file_path,
      .sessions_dir = sdir,
      .fallback_dir =
          dv->SessionDir().empty() ? dv->EffectiveCwd() : dv->SessionDir(),
      .effective_cwd = dv->EffectiveCwd(),
      .default_profile = std::string(gcfg.GetDefault("PROFILE").value_or("")),
      .sessions = ListAllSessions(sdir),
      .templates = DiscoverSessionTemplates(),
      .can_switch =
          [this]() { return llm->ActiveCount() == 0 && !editor->IsBabelRunning(); },
      .on_open_session =
          [this](const std::filesystem::path& path,
                 const std::string& jump_id) {
            dv->SwitchSessionFile(
                path, jump_id,
                llm->ActiveCount() > 0 || editor->IsBabelRunning());
          },
      .on_error = [this](const std::string& err) { transient_note = err; },
  }));
  SyncCaretBlink(false);
}

void ViewerApp::Impl::SyncWorkerInteractiveModals() {
  if (editor->IsEditorOpen()) {
    return;
  }
  if (const auto pending = llm->PendingApproval(); pending.has_value()) {
    if (pending->id != active_approval_id || !modals->HasId("approval")) {
      CancelActiveMouseDrags();
      active_approval_id = pending->id;
      modals->Push(MakeApprovalModal(ApprovalModalSpec{
          .lang = ui_lang,
          .request = *pending,
          .on_decide =
              [this](uint64_t req_id, llm::ApprovalDecision d) {
                active_approval_id = 0;
                llm->ResolveApproval(req_id, d);
              },
          .on_cancel_run =
              [this](const std::string& aid) {
                llm->CancelRun(aid);
                transient_note = TrStr(TextKey::NoteCancelling);
              },
      }));
    }
  } else if (active_approval_id != 0) {
    active_approval_id = 0;
    modals->CloseById("approval");
  }

  if (const auto pq = llm->PendingQuestion(); pq.has_value()) {
    if (pq->id != active_question_id || !modals->HasId("question")) {
      CancelActiveMouseDrags();
      active_question_id = pq->id;
      modals->Push(MakeQuestionModal(QuestionModalSpec{
          .lang = ui_lang,
          .request = *pq,
          .on_submit =
              [this](uint64_t req_id, llm::QuestionAnswer ans) {
                active_question_id = 0;
                llm->ResolveQuestion(req_id, std::move(ans));
              },
          .on_cancel_run =
              [this](const std::string& aid) {
                llm->CancelRun(aid);
                transient_note = TrStr(TextKey::NoteCancelling);
              },
      }));
    }
  } else if (active_question_id != 0) {
    active_question_id = 0;
    modals->CloseById("question");
  }
}

void ViewerApp::Impl::TriggerRevertCheckpointsAtCursor() {
  if (dv->CursorInPreamble() || options.file_path.empty()) {
    transient_note = TrStr(TextKey::NoteNoCheckpoint);
    return;
  }
  const std::string cur = dv->ActiveNodeId();
  std::vector<std::string> cp_ids;
  std::unordered_set<std::string_view> vis;
  auto collect_cps = [&](this auto&& self, std::string_view nid) -> void {
    const auto* n = doc.Find(nid);
    if (!n || !vis.insert(n->id).second) return;
    if (const auto cp = org::GetProperty(*n, "CHECKPOINT");
        cp && !cp->empty()) {
      cp_ids.emplace_back(*cp);
    }
    for (const auto& cid : n->children) {
      if (const auto* ch = doc.Find(cid);
          ch && ch->kind == org::NodeKind::Tool) {
        self(cid);
      }
    }
  };
  collect_cps(cur);
  if (cp_ids.empty()) {
    transient_note = TrStr(TextKey::NoteNoCheckpoint);
    return;
  }
  std::ranges::reverse(cp_ids);
  const std::filesystem::path ws =
      dv->EffectiveCwd().empty() ? dv->SessionDir() : dv->EffectiveCwd();
  size_t ok_count = 0;
  for (size_t i = 0; i < cp_ids.size(); ++i) {
    const auto res = util::RevertFileCheckpoint(options.file_path, ws,
                                                cp_ids[i], /*force=*/false);
    if (res.status == util::RevertResult::Status::Ok) {
      ++ok_count;
    } else if (res.status == util::RevertResult::Status::Conflict) {
      std::vector<std::string> remaining(
          cp_ids.begin() + static_cast<std::ptrdiff_t>(i), cp_ids.end());
      modals->Push(MakeRevertModal(RevertConfirmSpec{
          .conflict_rel_path = res.rel_path,
          .lang = ui_lang,
          .on_decide =
              [this, ws, rem = std::move(remaining)](bool force_overwrite) {
                if (!force_overwrite) {
                  transient_note = TrStr(TextKey::NoteCancelled);
                  return;
                }
                size_t ok = 0;
                std::string last_err;
                for (const auto& cid : rem) {
                  const auto r = util::RevertFileCheckpoint(
                      options.file_path, ws, cid, /*force=*/true);
                  if (r.status == util::RevertResult::Status::Ok) {
                    ++ok;
                  } else {
                    last_err = r.message;
                  }
                }
                if (ok > 0) {
                  transient_note =
                      TrStr(TextKey::NoteRevertedPrefix) + std::to_string(ok);
                } else if (!last_err.empty()) {
                  transient_note = TruncateDisplayCols(last_err, 80);
                }
              },
      }));
      SyncCaretBlink(false);
      return;
    } else {
      transient_note = TruncateDisplayCols(res.message, 80);
      return;
    }
  }
  transient_note =
      TrStr(TextKey::NoteRevertedPrefix) + std::to_string(ok_count);
}

void ViewerApp::Impl::TriggerBabelRunOrCancel() {
  if (auto done = editor->ReapBabelIfDone(!dv->ViewModel().IsEditing())) {
    dv->ApplyBabelCompleted(*done);
  }
  if (editor->IsBabelRunning()) {
    editor->CancelBabel();
    transient_note = TrStr(TextKey::NoteCancelling);
    return;
  }
  auto& org_view = dv->ViewModel();
  const auto blk = org_view.CodeBlockAtLine(org_view.CursorSourceLine());
  if (!blk.has_value() || blk->block_type != "src") {
    transient_note = TrStr(TextKey::NoteNoSrcBlock);
    return;
  }
  const std::string cur = dv->ActiveNodeId();
  const auto* node = doc.Find(cur);
  const auto* seg = dv->FindSegment(cur);
  if (!node || !seg) return;
  if (org::IsNodeReadOnly(doc, node->id)) {
    transient_note = TrStr(TextKey::NoteReadOnly);
    return;
  }
  if (!util::IsBabelLanguageSupported(blk->language)) {
    transient_note = blk->language.empty()
                         ? "missing src language"
                         : "unsupported lang: " + blk->language;
    return;
  }
  const auto& snap = org_view.Snapshot();
  const int seg_start_line =
      org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
  const size_t seg_end_byte =
      seg->view_start + (seg->length > 0 ? seg->length - 1 : 0);
  const int seg_end_line =
      org_view.LineForByte(static_cast<uint32_t>(seg_end_byte));
  if (blk->start_line < seg_start_line || blk->end_line > seg_end_line) {
    return;
  }
  size_t block_idx = 0;
  for (const auto& other : snap.blocks) {
    if (other.block_type == "src" && other.start_line >= seg_start_line &&
        other.end_line <= seg_end_line && other.start_line < blk->start_line) {
      ++block_idx;
    }
  }
  std::string code;
  for (int ln = blk->content_start_line; ln <= blk->content_end_line; ++ln) {
    if (ln > blk->content_start_line) code.push_back('\n');
    code += org::UnescapeOrgLine(snap.LineText(ln), /*block_mode=*/true);
  }
  util::BabelRequest req;
  req.language = blk->language;
  req.header_args = blk->header_args;
  req.code = code;
  req.session_path = options.file_path;
  req.working_dir = dv->EffectiveCwd();
  editor->StartBabel(std::move(req), cur, block_idx, std::move(code));
}

}  // namespace orgness::ui
