#include "ui/doc_view_internal.hpp"

#include "org/parser.hpp"
#include "org/schedule.hpp"
#include "util/checkpoints.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <ranges>
#include <utility>

namespace orgness::ui {

namespace {

std::string ShortNodeLabel(const org::OrgDocument& doc,
                           std::string_view id) {
  const auto* n = doc.Find(id);
  if (!n) {
    return {};
  }
  return TruncateDisplayCols(n->title, 28);
}

}  // namespace

org::ViewCursorState DocViewController::Impl::CaptureViewCursorState() const {
  org::ViewCursorState st;
  st.cursor_node_id = ActiveNodeId();
  if (const auto* seg = FindSegment(st.cursor_node_id)) {
    const int head_line =
        org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
    st.cursor_rel_line = std::max(0, org_view.CursorSourceLine() - head_line);
  }
  st.scroll_y = org_view.ScrollY();
  st.offset_in_vp = org_view.CursorVisualRow() - st.scroll_y;
  st.folded_ids = SnapshotFoldedNodeIds();
  st.body_folded_ids = SnapshotBodyFoldedNodeIds();
  st.inner_folds = SnapshotInnerFolds();
  st.marked_ids = marked_ids;
  st.narrow_root_id = narrow_root_id;
  st.saved_folded_outside_narrow = saved_folded_outside_narrow;
  st.thread_mode = thread_mode;
  st.thread_root_target = thread_root_target;
  st.has_fold_state = true;
  return st;
}

org::DocSnapshot DocViewController::Impl::CaptureDocSnapshot() const {
  const auto vs = CaptureViewCursorState();
  org::DocSnapshot snap;
  snap.doc = doc;
  snap.cursor_node_id = vs.cursor_node_id;
  snap.cursor_rel_line = vs.cursor_rel_line;
  snap.scroll_y = vs.scroll_y;
  snap.offset_in_vp = vs.offset_in_vp;
  snap.folded_ids = vs.folded_ids;
  snap.body_folded_ids = vs.body_folded_ids;
  snap.inner_folds = vs.inner_folds;
  snap.marked_ids = vs.marked_ids;
  snap.narrow_root_id = vs.narrow_root_id;
  snap.saved_folded_outside_narrow = vs.saved_folded_outside_narrow;
  snap.thread_mode = vs.thread_mode;
  snap.thread_root_target = vs.thread_root_target;
  return snap;
}

void DocViewController::Impl::RestoreDocSnapshot(org::DocSnapshot target) {
  const auto folded = target.folded_ids;
  const auto body_folded = target.body_folded_ids;
  const auto inner_folds = target.inner_folds;
  doc = std::move(target.doc);
  marked_ids = std::move(target.marked_ids);
  narrow_root_id = std::move(target.narrow_root_id);
  saved_folded_outside_narrow = std::move(target.saved_folded_outside_narrow);
  thread_mode = target.thread_mode;
  thread_root_target = std::move(target.thread_root_target);
  dirty = (doc.raw_source != last_clean_disk_content);
  ClearSearchState();
  if (filter_active) {
    saved_folded_before_filter.clear();
    saved_body_folded_before_filter.clear();
    filter_active = false;
    filter_query.clear();
    filter_match_ids.clear();
    filter_idx = -1;
    org_view.ClearHighlightedLines();
  }
  const int cw = ContentWidth();
  const int vp = PaneRows();
  LoadIntoView(/*use_initial_collapsed=*/false, folded);
  if (!thread_mode) {
    ApplyFoldSets(folded, body_folded);
    RestoreInnerFolds(inner_folds, {});
  }
  if (const auto* seg = FindSegment(target.cursor_node_id)) {
    const auto& view_snap = org_view.Snapshot();
    const int head_line =
        org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
    const size_t last_byte =
        seg->view_start + (seg->length > 0 ? seg->length - 1 : 0);
    const int last_line = org_view.LineForByte(static_cast<uint32_t>(last_byte));
    const int target_line =
        std::clamp(head_line + target.cursor_rel_line, head_line, last_line);
    org_view.RevealAndJumpToByte(
        view_snap.line_starts[static_cast<size_t>(target_line)], cw, vp);
    const int cur_vrow = org_view.CursorVisualRow();
    int scroll = target.scroll_y;
    if (cur_vrow < scroll) {
      scroll = cur_vrow;
    } else if (cur_vrow >= scroll + vp) {
      const int off = std::clamp(target.offset_in_vp, 0, vp - 1);
      scroll = cur_vrow - off;
    }
    org_view.SetScrollY(scroll, cw, vp);
  } else {
    org_view.SetScrollY(target.scroll_y, cw, vp);
  }
}

void DocViewController::Impl::ApplyHistoryStep(
    const org::UndoStepResult& step) {
  std::string sha;
  if (const auto* node = doc_history.Find(step.node_id)) {
    sha = node->content_sha256;
  } else {
    sha = util::Sha256Hex(step.raw_source);
  }

  org::OrgDocument parsed;
  bool cache_hit = false;
  for (auto it = parsed_doc_cache.begin(); it != parsed_doc_cache.end(); ++it) {
    if (it->sha256 == sha) {
      parsed = it->doc;
      auto entry = std::move(*it);
      parsed_doc_cache.erase(it);
      parsed_doc_cache.push_front(std::move(entry));
      cache_hit = true;
      break;
    }
  }
  if (!cache_hit) {
    parsed = org::ParseOrg(step.raw_source);
    parsed_doc_cache.push_front({sha, parsed});
    if (parsed_doc_cache.size() > kMaxParsedCache) {
      parsed_doc_cache.pop_back();
    }
  }

  org::DocSnapshot snap;
  snap.doc = std::move(parsed);
  if (step.view_state.has_value() && step.view_state->has_fold_state) {
    const auto& vs = *step.view_state;
    snap.cursor_node_id = vs.cursor_node_id;
    snap.cursor_rel_line = vs.cursor_rel_line;
    snap.scroll_y = vs.scroll_y;
    snap.offset_in_vp = vs.offset_in_vp;
    snap.folded_ids = vs.folded_ids;
    snap.body_folded_ids = vs.body_folded_ids;
    snap.inner_folds = vs.inner_folds;
    snap.marked_ids = vs.marked_ids;
    snap.narrow_root_id = vs.narrow_root_id;
    snap.saved_folded_outside_narrow = vs.saved_folded_outside_narrow;
    snap.thread_mode = vs.thread_mode;
    snap.thread_root_target = vs.thread_root_target;
  } else {
    const auto cur_vs = CaptureViewCursorState();
    snap.cursor_node_id =
        (step.view_state.has_value() && !step.view_state->cursor_node_id.empty())
            ? step.view_state->cursor_node_id
            : cur_vs.cursor_node_id;
    snap.cursor_rel_line = step.view_state.has_value()
                               ? step.view_state->cursor_rel_line
                               : cur_vs.cursor_rel_line;
    snap.scroll_y = cur_vs.scroll_y;
    snap.offset_in_vp = cur_vs.offset_in_vp;
    snap.folded_ids = cur_vs.folded_ids;
    snap.body_folded_ids = cur_vs.body_folded_ids;
    snap.inner_folds = cur_vs.inner_folds;
    snap.marked_ids = cur_vs.marked_ids;
    snap.narrow_root_id = cur_vs.narrow_root_id;
    snap.saved_folded_outside_narrow = cur_vs.saved_folded_outside_narrow;
    snap.thread_mode = cur_vs.thread_mode;
    snap.thread_root_target = cur_vs.thread_root_target;
  }
  if (!snap.narrow_root_id.empty() && !snap.doc.Find(snap.narrow_root_id)) {
    snap.narrow_root_id.clear();
    snap.saved_folded_outside_narrow.clear();
  }
  if (snap.thread_mode && !snap.thread_root_target.empty() &&
      !snap.doc.Find(snap.thread_root_target)) {
    snap.thread_mode = false;
    snap.thread_root_target.clear();
  }
  RestoreDocSnapshot(std::move(snap));
}

void DocViewController::Impl::RecordEdit(org::DocSnapshot before,
                                         org::EditKind kind,
                                         std::string label) {
  if (before.doc.raw_source == doc.raw_source) {
    return;
  }
  const auto before_vs = before.ExtractViewState();
  const auto after_vs = CaptureViewCursorState();
  doc_history.CommitEdit(before.doc.raw_source, before_vs, doc.raw_source,
                         after_vs, kind, std::move(label));
  history_dirty = true;
}

bool DocViewController::Impl::PreviewHistoryNode(org::UndoNodeId target_id) {
  auto res = doc_history.JumpToNode(target_id);
  if (!res) {
    return false;
  }
  ApplyHistoryStep(*res);
  return true;
}

void DocViewController::Impl::LoadPersistentUndoTree() {
  parsed_doc_cache.clear();
  migrated_legacy_undo_path.clear();
  history_dirty = false;

  // Always reconcile persisted undo history against the unmodified on-disk
  // clean source (`last_clean_disk_content`) BEFORE layering any startup
  // mutations (e.g. auto #+CWD:, overdue schedule skips, stale run recovery)
  // so startup edits never forge a false ExternalDisk node or shift saved_id_.
  const std::string& disk_clean =
      last_clean_disk_content.empty() ? doc.raw_source : last_clean_disk_content;
  bool loaded = false;
  if (!doc.embedded_undo_tree_blob.empty()) {
    if (auto res = doc_history.LoadFromCompressedBase64(
            doc.embedded_undo_tree_blob, disk_clean);
        res) {
      util::Log().info("loaded embedded :ORGNESS_UNDO_TREE: nodes={} outcome={}",
                       doc_history.NodeCount(), static_cast<int>(*res));
      loaded = true;
    } else {
      util::Log().warn("ignoring unreadable embedded :ORGNESS_UNDO_TREE:: {}",
                       res.error());
    }
  }
  // Backward-compatible one-time migration from legacy XDG JSON state file.
  if (!loaded && !options.file_path.empty()) {
    const auto path = org::DocHistory::UndoTreeFilePathFor(options.file_path);
    std::error_code ec;
    if (!path.empty() && std::filesystem::exists(path, ec)) {
      if (auto res = doc_history.LoadFromFile(path, disk_clean); res) {
        util::Log().info("migrated legacy XDG undo-tree '{}' nodes={}",
                         path.string(), doc_history.NodeCount());
        migrated_legacy_undo_path = path;
        history_dirty = true;
        loaded = true;
      } else {
        util::Log().warn("ignoring unreadable legacy undo-tree '{}': {}",
                         path.string(), res.error());
      }
    }
  }
  if (!loaded) {
    const bool disk_exists = !options.file_path.empty() &&
                             std::filesystem::exists(options.file_path);
    doc_history.Reset(disk_clean, CaptureViewCursorState(),
                      /*saved_to_disk=*/disk_exists);
  }
  if (doc.raw_source != disk_clean) {
    doc_history.CommitEdit(disk_clean, std::nullopt, doc.raw_source,
                           CaptureViewCursorState(), org::EditKind::Other,
                           "startup");
    history_dirty = true;
  }
}

void DocViewController::Impl::SavePersistentUndoTree() {
  // Persist history-only changes (registers, pruned branches, undone branches,
  // legacy XDG migration) into the embedded :ORGNESS_UNDO_TREE: drawer when the
  // document text itself is clean and no external conflict exists.
  if (options.file_path.empty() || dirty || external_conflict ||
      (!history_dirty && migrated_legacy_undo_path.empty())) {
    return;
  }
  std::error_code ex_ec;
  if (!std::filesystem::exists(options.file_path, ex_ec) || ex_ec) {
    return;
  }
  std::string next_blob;
  if (doc_history.NodeCount() > 1 || !doc_history.Registers().empty()) {
    const std::optional<org::UndoNodeId> next_saved =
        (doc_history.CurrentSource() == doc.raw_source)
            ? std::optional<org::UndoNodeId>(doc_history.CurrentId())
            : std::nullopt;
    auto b64 = doc_history.SaveToCompressedBase64(options.file_path, next_saved);
    if (!b64) {
      util::Log().error("failed to persist :ORGNESS_UNDO_TREE:: {}",
                        b64.error());
      return;
    }
    next_blob = std::move(*b64);
  }
  if (next_blob == doc.embedded_undo_tree_blob &&
      migrated_legacy_undo_path.empty()) {
    history_dirty = false;
    return;
  }
  std::string disk_bytes = org::EmbedUndoTreeDrawer(doc.raw_source, next_blob);
  const auto res = org::SaveOrgAtomic(options.file_path, disk_bytes,
                                      last_disk_content, /*force=*/false);
  if (res.status == org::SaveStatus::Ok) {
    last_disk_content = std::move(disk_bytes);
    doc.embedded_undo_tree_blob = std::move(next_blob);
    doc.raw_disk_source = last_disk_content;
    history_dirty = false;
    if (!migrated_legacy_undo_path.empty()) {
      std::error_code rm_ec;
      std::filesystem::remove(migrated_legacy_undo_path, rm_ec);
      migrated_legacy_undo_path.clear();
    }
  }
}

void DocViewController::Impl::FlushPendingCheckboxTx() {
  if (checkbox_tx_pending) {
    checkbox_tx_pending = false;
    if (checkbox_tx_before.doc.raw_source != doc.raw_source) {
      const std::string lbl = ShortNodeLabel(doc, checkbox_tx_before.cursor_node_id);
      RecordEdit(std::move(checkbox_tx_before), org::EditKind::Checkbox, lbl);
    }
    checkbox_tx_before = {};
  }
}

org::DocSnapshot DocViewController::CaptureDocSnapshot() const {
  return impl_->CaptureDocSnapshot();
}
org::ViewCursorState DocViewController::CaptureViewCursorState() const {
  return impl_->CaptureViewCursorState();
}
void DocViewController::RestoreDocSnapshot(org::DocSnapshot target) {
  impl_->RestoreDocSnapshot(std::move(target));
}
void DocViewController::RecordEdit(org::DocSnapshot before,
                                   org::EditKind kind,
                                   std::string label) {
  impl_->RecordEdit(std::move(before), kind, std::move(label));
}
bool DocViewController::PreviewHistoryNode(org::UndoNodeId target_id) {
  return impl_->PreviewHistoryNode(target_id);
}
void DocViewController::LoadPersistentUndoTree() {
  impl_->LoadPersistentUndoTree();
}
void DocViewController::SavePersistentUndoTree() {
  impl_->SavePersistentUndoTree();
}
void DocViewController::MarkHistoryDirty() noexcept {
  impl_->history_dirty = true;
}
bool DocViewController::Undo(bool blocked_by_llm) {
  if (blocked_by_llm) {
    impl_->SetNote(impl_->TrKey(TextKey::NoteCancelRunningLlm));
    return false;
  }
  if (auto prev = impl_->doc_history.Undo(impl_->CaptureViewCursorState())) {
    impl_->history_dirty = true;
    impl_->ApplyHistoryStep(*prev);
    std::string note = impl_->TrKey(TextKey::NoteUndo);
    if (prev->child_count > 1) {
      note += " (" + std::to_string(prev->child_count) +
              impl_->TrKey(TextKey::UndoTreeBranchHintSuffix);
    }
    impl_->SetNote(std::move(note));
    return true;
  }
  impl_->SetNote(impl_->TrKey(TextKey::NoteNothingToUndo));
  return false;
}
bool DocViewController::Redo(bool blocked_by_llm) {
  if (blocked_by_llm) {
    impl_->SetNote(impl_->TrKey(TextKey::NoteCancelRunningLlm));
    return false;
  }
  if (auto next = impl_->doc_history.Redo(impl_->CaptureViewCursorState())) {
    impl_->history_dirty = true;
    impl_->ApplyHistoryStep(*next);
    std::string note = impl_->TrKey(TextKey::NoteRedo);
    if (next->child_count > 1) {
      note += " (" + std::to_string(next->child_count) +
              impl_->TrKey(TextKey::UndoTreeBranchHintSuffix);
    }
    impl_->SetNote(std::move(note));
    return true;
  }
  impl_->SetNote(impl_->TrKey(TextKey::NoteNothingToRedo));
  return false;
}
void DocViewController::FlushPendingCheckboxTx() {
  impl_->FlushPendingCheckboxTx();
}

bool DocViewController::DeleteActiveSubtree(
    const std::function<bool(std::string_view)>& is_node_running) {
  if (impl_->CursorInPreamble()) return false;
  const std::string cur = impl_->ActiveNodeId();
  const auto* node = impl_->doc.Find(cur);
  if (!node) return false;
  if (node->kind == org::NodeKind::System) {
    impl_->SetNote(impl_->TrKey(TextKey::NoteCannotDeleteSystem));
    return false;
  }
  auto subtree_any = [&](auto&& pred) -> bool {
    bool found = false;
    std::unordered_set<std::string_view> visited;
    auto walk = [&](this auto&& self, std::string_view id) -> void {
      if (found) return;
      const auto* n = impl_->doc.Find(id);
      if (!n || !visited.insert(n->id).second) return;
      if (pred(*n)) {
        found = true;
        return;
      }
      for (const auto& cid : n->children) self(cid);
    };
    walk(cur);
    return found;
  };
  if (subtree_any([](const org::OrgNode& n) {
        return n.kind == org::NodeKind::System;
      })) {
    impl_->SetNote(impl_->TrKey(TextKey::NoteSubtreeContainsSystem));
    return false;
  }
  if (is_node_running &&
      subtree_any(
          [&](const org::OrgNode& n) { return is_node_running(n.id); })) {
    impl_->SetNote(impl_->TrKey(TextKey::NoteCancelRunningLlm));
    return false;
  }

  std::string fallback_id;
  const std::vector<std::string>* siblings = nullptr;
  if (node->parent_id.empty()) {
    siblings = &impl_->doc.root_ids;
  } else if (const auto* parent = impl_->doc.Find(node->parent_id)) {
    siblings = &parent->children;
  }
  if (siblings) {
    const auto it = std::ranges::find(*siblings, cur);
    if (it != siblings->end()) {
      if (std::next(it) != siblings->end()) {
        fallback_id = *std::next(it);
      } else if (it != siblings->begin()) {
        fallback_id = *std::prev(it);
      }
    }
  }
  if (fallback_id.empty() && !node->parent_id.empty()) {
    fallback_id = node->parent_id;
  }

  const int prev_scroll = impl_->org_view.ScrollY();
  const int vp_now = impl_->PaneRows();
  const int cw_now = impl_->ContentWidth();
  impl_->org_view.Rows(cw_now);
  auto node_head_vrow = [&](const std::string& id) -> std::optional<int> {
    const auto* seg = impl_->FindSegment(id);
    if (!seg) return std::nullopt;
    const int line =
        impl_->org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
    const auto& rows = impl_->org_view.Rows(cw_now);
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
      if (rows[static_cast<size_t>(i)].source_line == line) return i;
    }
    return std::nullopt;
  };
  std::optional<int> target_offset_in_vp;
  const bool fallback_is_after =
      siblings && !fallback_id.empty() &&
      std::ranges::find(*siblings, fallback_id) >
          std::ranges::find(*siblings, cur);
  if (const auto ref_vrow =
          node_head_vrow(fallback_is_after ? cur : fallback_id)) {
    const int off = *ref_vrow - prev_scroll;
    if (off >= 0 && off < vp_now) {
      target_offset_in_vp = off;
    } else if (fallback_is_after && off < 0) {
      target_offset_in_vp = 0;
    }
  }

  const bool deleting_narrow_root =
      (!impl_->narrow_root_id.empty() && cur == impl_->narrow_root_id);
  auto folded = deleting_narrow_root ? impl_->MergeFoldedForWiden()
                                     : impl_->SnapshotFoldedNodeIds();
  const auto body_folded = impl_->SnapshotBodyFoldedNodeIds();
  const auto inner_folds = impl_->SnapshotInnerFolds();
  org::DocSnapshot before = impl_->CaptureDocSnapshot();
  const std::string del_label = ShortNodeLabel(impl_->doc, cur);
  const size_t removed_count = org::SubtreeNodeCount(impl_->doc, cur);
  if (!org::DeleteSubtree(impl_->doc, cur)) return false;

  impl_->RecordEdit(std::move(before), org::EditKind::DeleteSubtree, del_label);
  impl_->dirty = true;
  if (deleting_narrow_root) {
    impl_->narrow_root_id.clear();
    impl_->saved_folded_outside_narrow.clear();
  }
  auto prune_missing = [&](std::unordered_set<std::string>& ids) {
    std::erase_if(ids, [&](const std::string& id) {
      return impl_->doc.Find(id) == nullptr;
    });
  };
  prune_missing(folded);
  prune_missing(impl_->saved_folded_outside_narrow);
  prune_missing(impl_->saved_folded_before_filter);
  prune_missing(impl_->saved_body_folded_before_filter);
  std::erase_if(impl_->marked_ids, [&](const std::string& id) {
    return impl_->doc.Find(id) == nullptr;
  });
  ClearSearch();
  if (impl_->thread_mode) {
    if (!fallback_id.empty() && impl_->doc.Find(fallback_id)) {
      impl_->thread_root_target = fallback_id;
    } else {
      impl_->thread_mode = false;
      impl_->thread_root_target.clear();
    }
  }
  const int cw = impl_->ContentWidth();
  const int vp = impl_->PaneRows();
  impl_->LoadIntoView(/*use_initial_collapsed=*/false, folded);
  if (!impl_->thread_mode) {
    impl_->ApplyFoldSets(folded, body_folded);
    impl_->RestoreInnerFolds(inner_folds, {});
  }
  if (impl_->filter_active) {
    impl_->ApplySparseFilter(impl_->filter_query, /*jump_first=*/false);
  }
  if (const auto* seg = impl_->FindSegment(fallback_id)) {
    impl_->org_view.RevealAndJumpToByte(static_cast<uint32_t>(seg->view_start),
                                        cw, vp);
    const int cur_vrow = impl_->org_view.CursorVisualRow();
    if (target_offset_in_vp.has_value()) {
      impl_->org_view.SetScrollY(cur_vrow - *target_offset_in_vp, cw, vp);
    } else {
      impl_->org_view.SetScrollY(prev_scroll, cw, vp);
      const int clamped_scroll = impl_->org_view.ScrollY();
      if (cur_vrow < clamped_scroll) {
        impl_->org_view.SetScrollY(cur_vrow, cw, vp);
      } else if (cur_vrow >= clamped_scroll + vp) {
        impl_->org_view.SetScrollY(cur_vrow - vp + 1, cw, vp);
      }
    }
  } else {
    impl_->org_view.SetScrollY(prev_scroll, cw, vp);
  }
  impl_->SetNote(
      (removed_count > 1)
          ? (impl_->TrKey(TextKey::NoteDeletedPrefix) +
             std::to_string(removed_count) +
             impl_->TrKey(TextKey::NoteDeletedSuffix))
          : impl_->TrKey(TextKey::NoteDeletedSingle));
  return true;
}

bool DocViewController::MoveOrPromoteDemoteSubtree(int move_delta,
                                                   bool promote,
                                                   bool demote) {
  if (impl_->thread_mode) {
    impl_->SetNote(impl_->TrKey(TextKey::NoteExitThreadView));
    return false;
  }
  const std::string cur = impl_->ActiveNodeId();
  if (cur.empty()) return false;
  if (!impl_->narrow_root_id.empty()) {
    if (cur == impl_->narrow_root_id) return false;
    if (promote) {
      const auto* n = impl_->doc.Find(cur);
      const auto* nr = impl_->doc.Find(impl_->narrow_root_id);
      if (n && nr && n->parent_id == impl_->narrow_root_id &&
          n->level - 1 <= nr->level) {
        return false;
      }
    }
  }
  const auto* old_seg = impl_->FindSegment(cur);
  const int old_head_line =
      old_seg ? impl_->org_view.LineForByte(
                    static_cast<uint32_t>(old_seg->view_start))
              : 0;
  const int rel_line =
      std::max(0, impl_->org_view.CursorSourceLine() - old_head_line);
  const int prev_scroll = impl_->org_view.ScrollY();
  const int prev_offset_in_vp = impl_->org_view.CursorVisualRow() - prev_scroll;
  auto folded = impl_->SnapshotFoldedNodeIds();
  org::DocSnapshot before = impl_->CaptureDocSnapshot();

  bool changed = false;
  if (move_delta != 0) {
    changed = org::MoveSubtree(impl_->doc, cur, move_delta);
  } else if (promote) {
    changed = org::PromoteSubtree(impl_->doc, cur);
  } else if (demote) {
    changed = org::DemoteSubtree(impl_->doc, cur);
  }
  if (!changed) return false;

  impl_->RecordEdit(
      std::move(before),
      move_delta != 0 ? org::EditKind::MoveSubtree
                      : org::EditKind::PromoteDemote,
      ShortNodeLabel(impl_->doc, cur));
  impl_->dirty = true;
  if (const auto* moved = impl_->doc.Find(cur);
      moved && !moved->parent_id.empty()) {
    folded.erase(moved->parent_id);
  }
  impl_->LoadIntoView(false, folded);
  const int cw = impl_->ContentWidth();
  const int vp = impl_->PaneRows();
  if (const auto* new_seg = impl_->FindSegment(cur)) {
    const auto& snap = impl_->org_view.Snapshot();
    const int new_head_line =
        impl_->org_view.LineForByte(static_cast<uint32_t>(new_seg->view_start));
    const size_t last_byte =
        new_seg->view_start + (new_seg->length > 0 ? new_seg->length - 1 : 0);
    const int new_last_line =
        impl_->org_view.LineForByte(static_cast<uint32_t>(last_byte));
    const int target_line =
        std::clamp(new_head_line + rel_line, new_head_line, new_last_line);
    impl_->org_view.RevealAndJumpToByte(
        snap.line_starts[static_cast<size_t>(target_line)], cw, vp);
    const int target_scroll =
        (prev_offset_in_vp >= 0 && prev_offset_in_vp < vp)
            ? (impl_->org_view.CursorVisualRow() - prev_offset_in_vp)
            : prev_scroll;
    impl_->org_view.SetScrollY(target_scroll, cw, vp);
  }
  return true;
}

void DocViewController::CycleTodoAtCursor() {
  if (impl_->CursorInPreamble()) return;
  const std::string cur = impl_->ActiveNodeId();
  const auto* n = impl_->doc.Find(cur);
  if (!n || org::IsNodeReadOnly(impl_->doc, n->id)) {
    impl_->SetNote(impl_->TrKey(TextKey::NoteReadOnly));
    return;
  }
  const auto folded = impl_->SnapshotFoldedNodeIds();
  const auto body_folded = impl_->SnapshotBodyFoldedNodeIds();
  const auto inner_folds = impl_->SnapshotInnerFolds();
  const int prev_scroll = impl_->org_view.ScrollY();
  org::DocSnapshot before = impl_->CaptureDocSnapshot();
  std::string next_kw;
  if (org::CycleNodeTodoKeyword(impl_->doc, n->id, &next_kw)) {
    impl_->RecordEdit(std::move(before), org::EditKind::TodoCycle, next_kw);
    impl_->dirty = true;
    impl_->LoadIntoView(false, folded);
    if (!impl_->thread_mode) {
      impl_->ApplyFoldSets(folded, body_folded);
      impl_->RestoreInnerFolds(inner_folds, {});
    }
    impl_->JumpToNode(cur);
    impl_->org_view.SetScrollY(prev_scroll, impl_->ContentWidth(),
                               impl_->PaneRows());
  }
}

void DocViewController::ToggleTagAtCursor(std::string_view tag) {
  if (impl_->CursorInPreamble()) {
    return;
  }
  const std::string cur = impl_->ActiveNodeId();
  org::DocSnapshot before = impl_->CaptureDocSnapshot();
  if (!cur.empty() && org::ToggleNodeTag(impl_->doc, cur, tag)) {
    impl_->RecordEdit(std::move(before), org::EditKind::TagToggle,
                      ":" + std::string(tag) + ":");
    impl_->dirty = true;
    const auto folded = impl_->SnapshotFoldedNodeIds();
    impl_->LoadIntoView(false, folded);
    impl_->JumpToNode(cur);
  }
}

void DocViewController::ApplyProfileSelection(int scope,
                                              const std::string& target_id,
                                              std::string_view profile_name) {
  const bool prev_preamble = impl_->CursorInPreamble();
  const std::string prev_node = impl_->ActiveNodeId();
  const int prev_scroll = impl_->org_view.ScrollY();
  const auto folded = impl_->SnapshotFoldedNodeIds();
  const auto body_folded = impl_->SnapshotBodyFoldedNodeIds();
  const auto inner_folds = impl_->SnapshotInnerFolds();
  org::DocSnapshot before = impl_->CaptureDocSnapshot();
  bool changed = false;
  if (scope == 1 && !target_id.empty() && impl_->doc.Find(target_id)) {
    changed = profile_name.empty()
                  ? org::RemoveNodeProperty(impl_->doc, target_id, "PROFILE")
                  : org::UpsertNodeProperties(
                        impl_->doc, target_id,
                        {{"PROFILE", std::string(profile_name)}});
  } else {
    changed = org::UpsertFileKeyword(impl_->doc, "PROFILE", profile_name);
  }
  if (changed) {
    impl_->RecordEdit(std::move(before), org::EditKind::PropertyEdit,
                      profile_name.empty()
                          ? std::string("PROFILE (clear)")
                          : ("PROFILE=" + std::string(profile_name)));
    impl_->dirty = true;
    impl_->LoadIntoView(false, folded);
    if (!impl_->thread_mode) {
      impl_->ApplyFoldSets(folded, body_folded);
      impl_->RestoreInnerFolds(inner_folds, {});
    }
    if (prev_preamble) {
      impl_->org_view.JumpTop();
    } else if (!prev_node.empty() && impl_->doc.Find(prev_node)) {
      impl_->JumpToNode(prev_node);
    }
    impl_->org_view.SetScrollY(prev_scroll, impl_->ContentWidth(),
                               impl_->PaneRows());
  }
  impl_->SetNote(profile_name.empty()
                     ? impl_->TrKey(TextKey::NoteProfileCleared)
                     : (impl_->TrKey(TextKey::NoteProfileSetPrefix) +
                        std::string(profile_name)));
}

void DocViewController::CommitScheduleChange(
    const std::string& target_id,
    int kind,
    const std::optional<org::OrgTimestamp>& ts) {
  if (target_id.empty() || !impl_->doc.Find(target_id)) return;
  const auto folded = impl_->SnapshotFoldedNodeIds();
  const auto body_folded = impl_->SnapshotBodyFoldedNodeIds();
  const auto inner_folds = impl_->SnapshotInnerFolds();
  org::DocSnapshot before = impl_->CaptureDocSnapshot();
  const bool updated = (kind == 1)
                           ? org::SetNodeDeadline(impl_->doc, target_id, ts)
                           : org::SetNodeScheduled(impl_->doc, target_id, ts);
  if (updated) {
    impl_->RecordEdit(std::move(before), org::EditKind::ScheduleEdit,
                      kind == 1 ? "DEADLINE" : "SCHEDULED");
    impl_->dirty = true;
    impl_->LoadIntoView(false, folded);
    if (!impl_->thread_mode) {
      impl_->ApplyFoldSets(folded, body_folded);
      impl_->RestoreInnerFolds(inner_folds, target_id);
    }
    impl_->JumpToNode(target_id);
    const org::OrgNode* tn = impl_->doc.Find(target_id);
    if (kind == 1) {
      impl_->SetNote(ts.has_value()
                         ? (impl_->TrKey(TextKey::NoteDeadlinePrefix) +
                            org::FormatOrgTimestamp(*ts))
                         : impl_->TrKey(TextKey::NoteDeadlineCleared));
    } else if (!ts.has_value()) {
      impl_->SetNote(impl_->TrKey(TextKey::NoteScheduleCleared));
    } else if (tn && tn->kind != org::NodeKind::User &&
               tn->kind != org::NodeKind::Merge) {
      impl_->SetNote(impl_->TrKey(TextKey::NoteScheduleAutoRunHint));
    } else {
      impl_->SetNote(impl_->TrKey(TextKey::NoteScheduledPrefix) +
                     org::FormatOrgTimestamp(*ts));
    }
  } else if (!ts.has_value()) {
    impl_->SetNote(impl_->TrKey(kind == 1 ? TextKey::NoteNoDeadlineToClear
                                          : TextKey::NoteNoScheduleToClear));
  }
}

}  // namespace orgness::ui
