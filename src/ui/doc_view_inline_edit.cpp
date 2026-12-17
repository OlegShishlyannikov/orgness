#include "ui/doc_view_internal.hpp"

#include "org/escape.hpp"
#include "util/babel.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace orgness::ui {

void DocViewController::Impl::UnfoldConsumedRawChildren(
    const std::string& root_id,
    size_t consumed,
    std::unordered_set<std::string>* drop_folded,
    std::unordered_set<std::string>* drop_body_folded,
    uint32_t shift_after,
    uint32_t shift_bytes) {
  const auto* root = doc.Find(root_id);
  if (!root || consumed == 0) return;
  const size_t limit = std::min(consumed, root->children.size());
  std::unordered_set<std::string_view> visited;
  auto unfold_sub = [&](this auto&& self, std::string_view id) -> void {
    const auto* node = doc.Find(id);
    if (!node || !visited.insert(node->id).second) return;
    if (drop_folded) drop_folded->erase(node->id);
    if (drop_body_folded) drop_body_folded->erase(node->id);
    if (const auto* seg = FindSegment(node->id)) {
      uint32_t view_start = static_cast<uint32_t>(seg->view_start);
      if (shift_bytes > 0 && view_start >= shift_after) {
        view_start += shift_bytes;
      }
      const int head_line = org_view.LineForByte(view_start);
      if (org_view.IsLineFolded(head_line) ||
          org_view.IsLineBodyFolded(head_line)) {
        org_view.SetLineFolded(head_line, false);
      }
      const auto& snap = org_view.Snapshot();
      if (head_line + 1 < snap.LineCount() &&
          snap.line_starts[static_cast<size_t>(head_line + 1)] <
              static_cast<size_t>(view_start) + seg->length &&
          org_view.IsLineFolded(head_line + 1)) {
        const std::string_view next_line =
            util::TrimAllWs(snap.LineText(head_line + 1));
        if (util::EqualsIgnoreCaseAscii(next_line, ":PROPERTIES:")) {
          org_view.SetLineFolded(head_line + 1, false);
        }
      }
    }
    for (const auto& cid : node->children) {
      self(cid);
    }
  };
  for (size_t i = 0; i < limit; ++i) {
    unfold_sub(root->children[i]);
  }
}

EditableRegion DocViewController::Impl::ResolveEditableRegion(
    const std::string& cur_id,
    bool insert_nl_if_empty) {
  EditableRegion out;
  const auto* cur_node = doc.Find(cur_id);
  if (!cur_node || org::IsNodeReadOnly(doc, cur_node->id)) {
    return out;
  }
  const std::string root_id = cur_node->id;
  const auto* root = cur_node;
  const auto* root_seg = FindSegment(root_id);
  if (!root || !root_seg) return out;
  size_t consumed =
      thread_mode ? 0 : org::LeadingEditableRawChildCount(doc, root_id);
  const SourceSegment* last_seg = nullptr;
  if (consumed > 0) {
    std::string last_id = root->children[consumed - 1];
    std::unordered_set<std::string> visited;
    visited.insert(last_id);
    while (const auto* dn = doc.Find(last_id)) {
      if (dn->children.empty() || !visited.insert(dn->children.back()).second) {
        break;
      }
      last_id = dn->children.back();
    }
    last_seg = FindSegment(last_id);
    if (!last_seg) consumed = 0;
  }
  const std::string& view_src = org_view.Snapshot().source;
  const size_t root_len =
      root_seg->view_start <= view_src.size()
          ? std::min(root_seg->length, view_src.size() - root_seg->view_start)
          : 0;
  const std::string_view root_slice(view_src.data() + root_seg->view_start,
                                    root_len);
  const size_t hdr = org::NodeHeaderEndOffset(root_slice);
  const size_t abs_hdr = root_seg->view_start + hdr;
  if (consumed > 0) {
    const size_t last_len =
        last_seg->view_start <= view_src.size()
            ? std::min(last_seg->length, view_src.size() - last_seg->view_start)
            : 0;
    const size_t last_end = last_seg->view_start + last_len;
    if (abs_hdr >= last_end || view_src[abs_hdr] != '\n') return out;
    out.valid = true;
    out.root_id = root_id;
    out.consumed = consumed;
    out.edit_start = static_cast<uint32_t>(abs_hdr + 1);
    out.edit_end = static_cast<uint32_t>(last_end);
    return out;
  }
  if (hdr < root_slice.size() && root_slice[hdr] == '\n') {
    out.valid = true;
    out.root_id = root_id;
    out.consumed = 0;
    out.edit_start = static_cast<uint32_t>(abs_hdr + 1);
    out.edit_end =
        static_cast<uint32_t>(root_seg->view_start + root_slice.size());
    return out;
  }
  if (!insert_nl_if_empty) return out;
  const uint32_t ins = static_cast<uint32_t>(abs_hdr);
  org_view.ReplaceRange(ins, ins, "\n");
  out.valid = true;
  out.root_id = root_id;
  out.consumed = 0;
  out.edit_start = ins + 1;
  out.edit_end = ins + 1;
  out.inserted_nl = true;
  out.sep_pos = ins;
  return out;
}

EditableRegion DocViewController::Impl::ResolvePreambleRegion() const {
  EditableRegion out;
  if (thread_mode || !narrow_root_id.empty()) return out;
  const std::string& view_src = org_view.Snapshot().source;
  size_t end = segments.empty()
                   ? view_src.size()
                   : std::min(segments.front().view_start, view_src.size());
  while (end > 0 && (view_src[end - 1] == '\n' || view_src[end - 1] == '\r')) {
    const size_t nl = view_src.rfind('\n', end - 1);
    const size_t ls = (nl == std::string::npos) ? 0 : nl + 1;
    bool blank = true;
    for (size_t i = ls; i < end; ++i) {
      if (!util::IsAsciiSpace(view_src[i])) {
        blank = false;
        break;
      }
    }
    if (!blank) break;
    end = (nl == std::string::npos) ? 0 : nl;
  }
  while (end > 0 && (view_src[end - 1] == '\r' || view_src[end - 1] == '\n')) {
    --end;
  }
  out.valid = true;
  out.edit_start = 0;
  out.edit_end = static_cast<uint32_t>(end);
  return out;
}

void DocViewController::Impl::StartInlineEditWithRegion(
    bool in_preamble,
    const EditableRegion& region,
    std::unordered_set<std::string> pre_folded,
    std::unordered_set<std::string> pre_body_folded,
    std::vector<org::InnerFoldState> pre_inner_folds) {
  const int cur_line = org_view.CursorSourceLine();
  if (!in_preamble) {
    if (const auto* root_seg = FindSegment(region.root_id)) {
      const int head_line =
          org_view.LineForByte(static_cast<uint32_t>(root_seg->view_start));
      if (org_view.IsLineFolded(head_line) ||
          org_view.IsLineBodyFolded(head_line)) {
        org_view.SetLineFolded(head_line, false);
      }
    }
    pre_folded.erase(region.root_id);
    pre_body_folded.erase(region.root_id);
    UnfoldConsumedRawChildren(
        region.root_id, region.consumed, &pre_folded, &pre_body_folded,
        region.inserted_nl ? region.sep_pos
                           : std::numeric_limits<uint32_t>::max(),
        region.inserted_nl ? 1u : 0u);
  }
  const auto& snap = org_view.Snapshot();
  const uint32_t line_end =
      snap.line_ends.empty()
          ? region.edit_start
          : snap.line_ends[static_cast<size_t>(std::clamp(
                cur_line, 0, static_cast<int>(snap.line_ends.size()) - 1))];
  const uint32_t caret =
      in_preamble
          ? std::clamp(line_end, region.edit_start, region.edit_end)
          : ((!region.inserted_nl && line_end >= region.edit_start &&
              line_end <= region.edit_end)
                 ? line_end
                 : region.edit_start);
  inline_edit_preamble = in_preamble;
  inline_edit_node_id = region.root_id;
  inline_edit_consumed_children = region.consumed;
  inline_edit_start = region.edit_start;
  inline_inserted_nl = region.inserted_nl;
  inline_edit_sep_pos = region.sep_pos;
  inline_edit_initial_text = snap.source.substr(
      region.edit_start, region.edit_end - region.edit_start);
  const int vp = edit_mode ? PaneRows() : std::max(1, PaneRows() - 1);
  if (org_view.BeginInlineEdit(region.edit_start, region.edit_end, caret,
                               ContentWidth(), vp)) {
    inline_edit_folded = std::move(pre_folded);
    inline_edit_body_folded = std::move(pre_body_folded);
    inline_edit_inner_folds = std::move(pre_inner_folds);
    edit_mode = true;
    edit_mode_col = org_view.CaretVisualColumn();
  } else {
    if (inline_inserted_nl) {
      org_view.ReplaceRange(inline_edit_sep_pos, inline_edit_sep_pos + 1, "");
      inline_inserted_nl = false;
    }
    inline_edit_preamble = false;
    inline_edit_node_id.clear();
    inline_edit_consumed_children = 0;
    inline_edit_initial_text.clear();
  }
}

void DocViewController::Impl::BeginInlineEdit() {
  auto pre_folded = SnapshotFoldedNodeIds();
  auto pre_body_folded = SnapshotBodyFoldedNodeIds();
  auto pre_inner_folds = SnapshotInnerFolds();
  const bool in_preamble = CursorInPreamble();
  EditableRegion region;
  if (in_preamble) {
    region = ResolvePreambleRegion();
  } else {
    const std::string cur = ActiveNodeId();
    const auto* n = doc.Find(cur);
    if (!n) return;
    if (org::IsNodeReadOnly(doc, n->id)) {
      SetNote(TrKey(TextKey::NoteReadOnly));
      return;
    }
    region = ResolveEditableRegion(cur, /*insert_nl_if_empty=*/true);
  }
  if (!region.valid) return;
  StartInlineEditWithRegion(in_preamble, region, std::move(pre_folded),
                            std::move(pre_body_folded),
                            std::move(pre_inner_folds));
}

void DocViewController::Impl::OpenNewDraftInline(
    const std::string& node_id,
    org::DocSnapshot before,
    const std::unordered_set<std::string>& preserve_folded) {
  const auto* n = doc.Find(node_id);
  if (!n) return;
  std::optional<size_t> extra_nl_at;
  if (!thread_mode && narrow_root_id.empty()) {
    const std::string_view slice = doc.NodeRawSlice(*n);
    const size_t hdr = org::NodeHeaderEndOffset(slice);
    if (hdr == slice.size()) {
      extra_nl_at = n->own_start_byte + hdr;
    }
  }
  const bool applied_extra_nl = LoadIntoViewImpl(
      /*use_initial_collapsed=*/false, preserve_folded, extra_nl_at,
      /*preserve_scroll=*/false);
  JumpToNode(node_id);
  draft_new_node_id = node_id;
  draft_undo_before = std::move(before);
  if (applied_extra_nl && extra_nl_at.has_value()) {
    auto pre_folded = SnapshotFoldedNodeIds();
    auto pre_body_folded = SnapshotBodyFoldedNodeIds();
    auto pre_inner_folds = SnapshotInnerFolds();
    EditableRegion region;
    region.valid = true;
    region.root_id = node_id;
    region.consumed = 0;
    region.edit_start = static_cast<uint32_t>(*extra_nl_at + 1);
    region.edit_end = static_cast<uint32_t>(*extra_nl_at + 1);
    region.inserted_nl = true;
    region.sep_pos = static_cast<uint32_t>(*extra_nl_at);
    StartInlineEditWithRegion(/*in_preamble=*/false, region,
                              std::move(pre_folded), std::move(pre_body_folded),
                              std::move(pre_inner_folds));
    if (!org_view.IsEditing()) {
      // Revert the pre-inserted newline if inline editing could not start.
      (void)LoadIntoViewImpl(/*use_initial_collapsed=*/false, preserve_folded,
                             std::nullopt, /*preserve_scroll=*/false);
      JumpToNode(node_id);
    }
  } else {
    BeginInlineEdit();
  }
}

void DocViewController::Impl::SyncInlineEditToCursor(int preferred_col) {
  if (!edit_mode || org_view.IsEditing()) return;
  const bool in_preamble = CursorInPreamble();
  const std::string cur = in_preamble ? std::string{} : ActiveNodeId();
  const int cw = ContentWidth();
  const int vp = PaneRows();
  const auto& rows = org_view.Rows(cw);
  const int vrow = org_view.CursorVisualRow();
  if (vrow < 0 || vrow >= static_cast<int>(rows.size())) return;
  const auto row = rows[static_cast<size_t>(vrow)];
  if (row.media_row >= 0 || org_view.IsLineFolded(row.source_line)) return;
  const EditableRegion region =
      in_preamble ? ResolvePreambleRegion()
                  : ResolveEditableRegion(cur, /*insert_nl_if_empty=*/false);
  if (!region.valid) return;
  if (row.byte_end < region.edit_start || row.byte_start > region.edit_end) {
    return;
  }
  if (!in_preamble) {
    UnfoldConsumedRawChildren(region.root_id, region.consumed);
  }
  const std::string& view_src = org_view.Snapshot().source;
  inline_edit_preamble = in_preamble;
  inline_edit_node_id = region.root_id;
  inline_edit_consumed_children = region.consumed;
  inline_edit_start = region.edit_start;
  inline_inserted_nl = false;
  inline_edit_sep_pos = 0;
  inline_edit_initial_text = view_src.substr(
      region.edit_start, region.edit_end - region.edit_start);
  const int indent = row.indent_cols;
  if (org_view.BeginInlineEdit(region.edit_start, region.edit_end,
                               std::max(region.edit_start, row.byte_start), cw,
                               vp)) {
    inline_edit_folded = SnapshotFoldedNodeIds();
    inline_edit_body_folded = SnapshotBodyFoldedNodeIds();
    inline_edit_inner_folds = SnapshotInnerFolds();
    org_view.MoveCaretToVisualPos(org_view.CursorVisualRow(),
                                  indent + std::max(0, preferred_col), cw);
  }
}

bool DocViewController::Impl::TryBeginInlineEditAtVisualPos(int visual_row,
                                                            int col) {
  if (!edit_mode || org_view.IsEditing()) {
    return false;
  }
  const int cw = ContentWidth();
  const auto& rows = org_view.Rows(cw);
  if (visual_row < 0 || visual_row >= static_cast<int>(rows.size())) {
    return false;
  }
  const auto row = rows[static_cast<size_t>(visual_row)];
  if (row.media_row >= 0 || org_view.IsLineFolded(row.source_line)) {
    return false;
  }
  const auto& snap = org_view.Snapshot();
  if (snap.line_starts.empty()) {
    return false;
  }
  const int line = std::clamp(row.source_line, 0,
                              static_cast<int>(snap.line_starts.size()) - 1);
  const size_t line_byte = snap.line_starts[static_cast<size_t>(line)];
  const bool in_preamble =
      !thread_mode && narrow_root_id.empty() &&
      (segments.empty() || line_byte < segments.front().view_start);
  std::string target_id;
  if (!in_preamble) {
    for (const auto& seg : segments) {
      if (line_byte >= seg.view_start) {
        target_id = seg.node_id;
      } else {
        break;
      }
    }
    if (target_id.empty() && !segments.empty()) {
      target_id = segments.front().node_id;
    }
  }
  const EditableRegion region =
      in_preamble
          ? ResolvePreambleRegion()
          : ResolveEditableRegion(target_id, /*insert_nl_if_empty=*/false);
  if (!region.valid || row.byte_end < region.edit_start ||
      row.byte_start > region.edit_end) {
    return false;
  }
  org_view.SelectVisualRow(visual_row, cw);
  const int local_col = std::max(0, col - row.indent_cols);
  edit_mode_col = local_col;
  SyncInlineEditToCursor(local_col);
  return org_view.IsEditing();
}

bool DocViewController::Impl::CommitInlineEdit() {
  if (!org_view.IsEditing()) return false;
  const int prev_scroll = org_view.ScrollY();
  const int prev_offset_in_vp = org_view.CursorVisualRow() - prev_scroll;
  const bool was_preamble = inline_edit_preamble;
  inline_edit_preamble = false;
  const std::string node_id = std::move(inline_edit_node_id);
  const size_t consumed = inline_edit_consumed_children;
  inline_edit_node_id.clear();
  inline_edit_consumed_children = 0;
  const uint32_t caret = org_view.CaretByte();
  const size_t rel_caret = (caret >= inline_edit_start)
                               ? static_cast<size_t>(caret - inline_edit_start)
                               : 0;
  const std::string edited(org_view.EditedText());
  auto folded = std::move(inline_edit_folded);
  auto body_folded = std::move(inline_edit_body_folded);
  auto inner_folds = std::move(inline_edit_inner_folds);
  inline_edit_folded.clear();
  inline_edit_body_folded.clear();
  inline_edit_inner_folds.clear();
  auto reload_preserving_folds = [&]() {
    LoadIntoView(false, folded);
    if (filter_active && !thread_mode) {
      ApplyFoldSets(folded, body_folded);
    }
    RestoreInnerFolds(inner_folds, was_preamble ? std::string_view{}
                                                : std::string_view(node_id));
  };
  org_view.EndInlineEdit();

  const bool is_draft =
      (!draft_new_node_id.empty() && draft_new_node_id == node_id);
  std::optional<org::DocSnapshot> pending_draft_undo;
  if (is_draft) {
    pending_draft_undo = std::move(draft_undo_before);
    draft_undo_before.reset();
    draft_new_node_id.clear();
  }
  if (is_draft) {
    inline_inserted_nl = false;
    inline_edit_initial_text.clear();
    const int cw = ContentWidth();
    const int vp = PaneRows();
    if (!HasNonWhitespace(edited)) {
      org::DeleteSubtree(doc, node_id);
      std::string restore_id;
      if (pending_draft_undo.has_value()) {
        restore_id = pending_draft_undo->cursor_node_id;
        thread_mode = pending_draft_undo->thread_mode;
        thread_root_target = pending_draft_undo->thread_root_target;
        narrow_root_id = pending_draft_undo->narrow_root_id;
      }
      dirty = (doc.raw_source != last_clean_disk_content);
      reload_preserving_folds();
      if (!restore_id.empty()) {
        JumpToNode(restore_id);
      }
      return false;
    }
    auto [new_title, new_body] = SplitDraftTitleAndBody(edited);
    if (const auto* n = doc.Find(node_id);
        n && n->title.empty() && !new_title.empty()) {
      org::RenameNode(doc, node_id, new_title);
      org::SetNodeRawSubtreeBody(doc, node_id, consumed, new_body);
    } else {
      org::SetNodeRawSubtreeBody(doc, node_id, consumed, edited);
    }
    if (pending_draft_undo.has_value()) {
      const auto* dn = doc.Find(node_id);
      const std::string lbl = dn ? TruncateDisplayCols(dn->title, 28) : "";
      RecordEdit(std::move(*pending_draft_undo), org::EditKind::InlineEdit,
                 lbl);
    }
    dirty = true;
    reload_preserving_folds();
    JumpToNode(node_id);
    org_view.SetScrollY(org_view.ScrollY(), cw, vp);
    return true;
  }

  if (edited == inline_edit_initial_text) {
    if (inline_inserted_nl) {
      org_view.ReplaceRange(inline_edit_sep_pos, inline_edit_sep_pos + 1, "");
      inline_inserted_nl = false;
    }
    inline_edit_initial_text.clear();
    return false;
  }
  inline_inserted_nl = false;
  inline_edit_initial_text.clear();
  const int cw = ContentWidth();
  const int vp = PaneRows();
  org::DocSnapshot before = CaptureDocSnapshot();
  before.folded_ids = folded;
  before.body_folded_ids = body_folded;
  before.cursor_node_id = node_id;
  before.scroll_y = prev_scroll;
  before.offset_in_vp = prev_offset_in_vp;
  if (was_preamble) {
    const std::string prev_cwd_raw = org::GetTrimmedCwdKeyword(doc);
    org::SetDocumentPreamble(doc, edited);
    RecordEdit(std::move(before), org::EditKind::InlineEdit, "preamble");
    dirty = true;
    reload_preserving_folds();
    const size_t new_sz = org_view.Snapshot().source.size();
    const uint32_t target =
        static_cast<uint32_t>(std::min(rel_caret, new_sz));
    org_view.RevealAndJumpToByte(target, cw, vp);
    const int target_scroll =
        (prev_offset_in_vp >= 0 && prev_offset_in_vp < vp)
            ? (org_view.CursorVisualRow() - prev_offset_in_vp)
            : prev_scroll;
    org_view.SetScrollY(target_scroll, cw, vp);
    MaybePromptCreateCwd(prev_cwd_raw);
    return true;
  }
  if (!org::SetNodeRawSubtreeBody(doc, node_id, consumed, edited)) {
    reload_preserving_folds();
    org_view.SetScrollY(prev_scroll, cw, vp);
    return false;
  }
  const auto* en = doc.Find(node_id);
  RecordEdit(std::move(before), org::EditKind::InlineEdit,
             en ? TruncateDisplayCols(en->title, 28) : "");
  dirty = true;
  reload_preserving_folds();
  if (const auto* seg = FindSegment(node_id)) {
    const auto* n = doc.Find(node_id);
    const std::string_view new_slice =
        n ? doc.NodeRawSlice(*n) : std::string_view{};
    const size_t new_hdr = org::NodeHeaderEndOffset(new_slice);
    const size_t body_off =
        (new_hdr < new_slice.size() && new_slice[new_hdr] == '\n') ? new_hdr + 1
                                                                   : new_hdr;
    const size_t non_nl_before = static_cast<size_t>(std::count_if(
        edited.begin(),
        edited.begin() + static_cast<std::ptrdiff_t>(
                             std::min(rel_caret, edited.size())),
        [](char c) { return c != '\n' && c != '\r'; }));
    const std::string& new_src = org_view.Snapshot().source;
    size_t target = (non_nl_before == 0 && new_hdr == new_slice.size())
                        ? seg->view_start
                        : std::min(seg->view_start + body_off, new_src.size());
    size_t seen = 0;
    while (target < new_src.size() && seen < non_nl_before) {
      if (new_src[target] != '\n' && new_src[target] != '\r') ++seen;
      ++target;
    }
    org_view.RevealAndJumpToByte(static_cast<uint32_t>(target), cw, vp);
    const int target_scroll =
        (prev_offset_in_vp >= 0 && prev_offset_in_vp < vp)
            ? (org_view.CursorVisualRow() - prev_offset_in_vp)
            : prev_scroll;
    org_view.SetScrollY(target_scroll, cw, vp);
  } else {
    org_view.SetScrollY(prev_scroll, cw, vp);
  }
  return true;
}

const std::string& DocViewController::InlineEditNodeId() const noexcept {
  return impl_->inline_edit_node_id;
}
bool DocViewController::InlineEditPreamble() const noexcept {
  return impl_->inline_edit_preamble;
}
void DocViewController::StartDraftTracking(std::string node_id,
                                           org::DocSnapshot before) {
  impl_->draft_new_node_id = std::move(node_id);
  impl_->draft_undo_before = std::move(before);
}
void DocViewController::ClearDraftTracking() {
  impl_->draft_new_node_id.clear();
  impl_->draft_undo_before.reset();
}
std::optional<org::DocSnapshot> DocViewController::ReleaseDraftUndoBefore() {
  impl_->draft_new_node_id.clear();
  auto snap = std::move(impl_->draft_undo_before);
  impl_->draft_undo_before.reset();
  return snap;
}
void DocViewController::BeginInlineEdit() { impl_->BeginInlineEdit(); }
void DocViewController::OpenNewDraftInline(
    const std::string& node_id,
    org::DocSnapshot before,
    const std::unordered_set<std::string>& preserve_folded) {
  impl_->OpenNewDraftInline(node_id, std::move(before), preserve_folded);
}
void DocViewController::SyncInlineEditToCursor(int preferred_col) {
  impl_->SyncInlineEditToCursor(preferred_col);
}
bool DocViewController::TryBeginInlineEditAtVisualPos(int visual_row, int col) {
  return impl_->TryBeginInlineEditAtVisualPos(visual_row, col);
}
bool DocViewController::CommitInlineEdit() { return impl_->CommitInlineEdit(); }
bool DocViewController::ToggleCheckboxAtCursor() {
  return impl_->org_view.ToggleCheckboxAtCursor(impl_->org_callbacks);
}

void DocViewController::ApplyExternalEditorCommit(
    const EditorTempCommit& commit) {
  const auto folded = impl_->SnapshotFoldedNodeIds();
  org::DocSnapshot before = impl_->CaptureDocSnapshot();
  if (commit.is_preamble) {
    const std::string prev_cwd_raw = org::GetTrimmedCwdKeyword(impl_->doc);
    org::SetDocumentPreamble(impl_->doc, commit.updated_text);
    impl_->RecordEdit(std::move(before), org::EditKind::ExternalEditor,
                      "preamble");
    impl_->dirty = true;
    impl_->LoadIntoView(false, folded);
    impl_->org_view.JumpTop();
    impl_->MaybePromptCreateCwd(prev_cwd_raw);
  } else if (org::SetNodeRawSubtreeBody(impl_->doc, commit.node_id,
                                        commit.consumed_children,
                                        commit.updated_text)) {
    const auto* en = impl_->doc.Find(commit.node_id);
    impl_->RecordEdit(std::move(before), org::EditKind::ExternalEditor,
                      en ? TruncateDisplayCols(en->title, 28) : "");
    impl_->dirty = true;
    impl_->LoadIntoView(false, folded);
    impl_->JumpToNode(commit.node_id);
  }
}

void DocViewController::ApplyBabelCompleted(const BabelCompleted& done) {
  if (done.outcome.modify_document) {
    if (!impl_->doc.Find(done.node_id)) {
      impl_->SetNote("babel target changed");
      return;
    }
    const std::string old_body = org::GetNodeRawBody(impl_->doc, done.node_id);
    const auto updated = util::UpsertBabelResultInBody(
        old_body, done.block_index, done.code, done.outcome.formatted_result);
    if (!updated.has_value()) {
      impl_->SetNote("babel target changed");
      return;
    }
    if (*updated != old_body) {
      const std::string cur_node = impl_->ActiveNodeId();
      const auto* old_seg = impl_->FindSegment(cur_node);
      const int old_head_line =
          old_seg ? impl_->org_view.LineForByte(
                        static_cast<uint32_t>(old_seg->view_start))
                  : 0;
      const int rel_line =
          std::max(0, impl_->org_view.CursorSourceLine() - old_head_line);
      const int prev_scroll = impl_->org_view.ScrollY();
      const auto folded = impl_->SnapshotFoldedNodeIds();
      const int cw = impl_->ContentWidth();
      const int vp = impl_->PaneRows();
      org::DocSnapshot before = impl_->CaptureDocSnapshot();
      if (org::SetNodeRawBody(impl_->doc, done.node_id, *updated)) {
        const auto* bn = impl_->doc.Find(done.node_id);
        impl_->RecordEdit(std::move(before), org::EditKind::BabelRun,
                          bn ? TruncateDisplayCols(bn->title, 28) : "");
        impl_->dirty = true;
        impl_->LoadIntoView(false, folded);
        if (const auto* new_seg = impl_->FindSegment(cur_node)) {
          const auto& snap = impl_->org_view.Snapshot();
          const int new_head_line = impl_->org_view.LineForByte(
              static_cast<uint32_t>(new_seg->view_start));
          const size_t last_byte =
              new_seg->view_start +
              (new_seg->length > 0 ? new_seg->length - 1 : 0);
          const int new_last_line =
              impl_->org_view.LineForByte(static_cast<uint32_t>(last_byte));
          const int target_line = std::clamp(new_head_line + rel_line,
                                             new_head_line, new_last_line);
          impl_->org_view.RevealAndJumpToByte(
              snap.line_starts[static_cast<size_t>(target_line)], cw, vp);
        }
        impl_->org_view.SetScrollY(prev_scroll, cw, vp);
      }
    }
  }
  if (!done.outcome.notice.empty()) {
    impl_->SetNote(done.outcome.notice);
  }
}

}  // namespace orgness::ui
