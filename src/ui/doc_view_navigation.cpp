#include "ui/doc_view_internal.hpp"

#include "org/sparse_filter.hpp"

#include <algorithm>
#include <ranges>
#include <utility>

namespace orgness::ui {

std::string DocViewController::Impl::ActiveNodeId() const {
  if (segments.empty()) {
    return {};
  }
  const auto& snap = org_view.Snapshot();
  if (snap.line_starts.empty()) {
    return segments.front().node_id;
  }
  const int line = std::clamp(org_view.CursorSourceLine(), 0,
                              static_cast<int>(snap.line_starts.size()) - 1);
  const size_t byte = snap.line_starts[static_cast<size_t>(line)];
  std::string matched;
  for (const auto& seg : segments) {
    if (byte >= seg.view_start) {
      matched = seg.node_id;
    } else {
      break;
    }
  }
  return matched.empty() ? segments.front().node_id : matched;
}

bool DocViewController::Impl::CursorInPreamble() const {
  if (thread_mode || !narrow_root_id.empty()) {
    return false;
  }
  if (segments.empty()) {
    return true;
  }
  const auto& snap = org_view.Snapshot();
  if (snap.line_starts.empty()) {
    return true;
  }
  const int line = std::clamp(org_view.CursorSourceLine(), 0,
                              static_cast<int>(snap.line_starts.size()) - 1);
  return snap.line_starts[static_cast<size_t>(line)] <
         segments.front().view_start;
}

std::vector<std::string> DocViewController::Impl::CurrentScopeRoots() const {
  if (!narrow_root_id.empty() && doc.Find(narrow_root_id)) {
    return {narrow_root_id};
  }
  return doc.root_ids;
}

std::unordered_set<std::string> DocViewController::Impl::MergeFoldedForWiden() {
  std::unordered_set<std::string> merged = saved_folded_outside_narrow;
  for (const auto& seg : segments) {
    merged.erase(seg.node_id);
  }
  for (const auto& id : SnapshotFoldedNodeIds()) {
    merged.insert(id);
  }
  saved_folded_outside_narrow.clear();
  return merged;
}

bool DocViewController::Impl::JumpToNode(std::string_view id) {
  const auto* seg = FindSegment(id);
  if (!seg) return false;
  return org_view.RevealAndJumpToByte(static_cast<uint32_t>(seg->view_start),
                                      ContentWidth(), PaneRows());
}

bool DocViewController::Impl::JumpToNodeTop(std::string_view id) {
  if (!JumpToNode(id)) return false;
  org_view.SetScrollY(org_view.CursorVisualRow(), ContentWidth(), PaneRows());
  return true;
}

CursorAnchor DocViewController::Impl::CaptureCursorAnchor() {
  CursorAnchor a;
  a.scroll_y = org_view.ScrollY();
  a.offset_in_vp = org_view.CursorVisualRow() - a.scroll_y;
  const int cw = ContentWidth();
  const auto& rows = org_view.Rows(cw);
  const int vr = org_view.CursorVisualRow();
  const size_t byte =
      (vr >= 0 && vr < static_cast<int>(rows.size()))
          ? static_cast<size_t>(rows[static_cast<size_t>(vr)].byte_start)
          : 0;
  a.node_id = ActiveNodeId();
  if (const auto* seg = FindSegment(a.node_id);
      seg && byte >= seg->view_start) {
    a.rel_byte = std::min(byte - seg->view_start, seg->length);
  }
  return a;
}

void DocViewController::Impl::RestoreCursorAnchor(const CursorAnchor& a) {
  const int cw = ContentWidth();
  const int vp = PaneRows();
  if (const auto* seg = FindSegment(a.node_id)) {
    const size_t target = seg->view_start + std::min(a.rel_byte, seg->length);
    const int line = org_view.LineForByte(static_cast<uint32_t>(target));
    if (const auto hit = org_view.FindVisibleRowForLine(line, cw)) {
      org_view.SelectVisualRow(hit->visual_row, cw);
      const int target_scroll = (a.offset_in_vp >= 0 && a.offset_in_vp < vp)
                                    ? (hit->visual_row - a.offset_in_vp)
                                    : a.scroll_y;
      org_view.SetScrollY(target_scroll, cw, vp);
      return;
    }
  }
  org_view.SetScrollY(a.scroll_y, cw, vp);
}

JumpLocation DocViewController::Impl::CaptureJumpLocation(
    std::string footnote_name,
    std::optional<uint32_t> explicit_byte) const {
  JumpLocation loc;
  loc.node_id = ActiveNodeId();
  loc.offset_in_vp = org_view.CursorVisualRow() - org_view.ScrollY();
  loc.narrow_root_id = narrow_root_id;
  loc.thread_mode = thread_mode;
  loc.thread_root_target = thread_root_target;
  loc.footnote_name = std::move(footnote_name);
  if (const auto* seg = FindSegment(loc.node_id)) {
    const auto& snap = org_view.Snapshot();
    const int line = std::clamp(org_view.CursorSourceLine(), 0,
                                std::max(0, snap.LineCount() - 1));
    const size_t byte =
        explicit_byte.has_value()
            ? static_cast<size_t>(*explicit_byte)
            : (snap.line_starts.empty()
                   ? 0
                   : static_cast<size_t>(
                         snap.line_starts[static_cast<size_t>(line)]));
    loc.rel_byte = (byte >= seg->view_start) ? (byte - seg->view_start) : 0;
  }
  return loc;
}

void DocViewController::Impl::PushJumpLocation(JumpLocation loc) {
  if (loc.node_id.empty()) return;
  constexpr size_t kMaxJumpHistory = 64;
  if (jump_history.size() >= kMaxJumpHistory) {
    jump_history.erase(jump_history.begin());
  }
  jump_history.push_back(std::move(loc));
}

void DocViewController::Impl::WidenToFullDocument() {
  const auto restored = !narrow_root_id.empty()
                            ? MergeFoldedForWiden()
                            : std::unordered_set<std::string>{};
  thread_mode = false;
  narrow_root_id.clear();
  LoadIntoView(/*use_initial_collapsed=*/false, restored);
}

bool DocViewController::Impl::RestoreJumpLocation(const JumpLocation& loc) {
  if (!doc.Find(loc.node_id)) return false;
  if (loc.thread_mode && !loc.thread_root_target.empty() &&
      doc.Find(loc.thread_root_target)) {
    if (!thread_mode || thread_root_target != loc.thread_root_target) {
      thread_mode = true;
      thread_root_target = loc.thread_root_target;
      narrow_root_id.clear();
      saved_folded_outside_narrow.clear();
      LoadIntoView(false, {});
    }
  } else if (!loc.narrow_root_id.empty() && doc.Find(loc.narrow_root_id)) {
    if (thread_mode || narrow_root_id != loc.narrow_root_id) {
      auto current_folded = thread_mode ? std::unordered_set<std::string>{}
                                        : SnapshotFoldedNodeIds();
      thread_mode = false;
      if (narrow_root_id.empty()) {
        saved_folded_outside_narrow = current_folded;
      }
      current_folded.erase(loc.narrow_root_id);
      narrow_root_id = loc.narrow_root_id;
      LoadIntoView(false, current_folded);
    }
  } else if (thread_mode || !narrow_root_id.empty()) {
    WidenToFullDocument();
  }
  const auto* seg = FindSegment(loc.node_id);
  if (!seg) return false;
  const int cw = ContentWidth();
  const int vp = PaneRows();
  const uint32_t target_byte = static_cast<uint32_t>(
      seg->view_start + std::min(loc.rel_byte, seg->length));
  if (!org_view.RevealAndJumpToByte(target_byte, cw, vp)) return false;
  if (loc.offset_in_vp >= 0 && loc.offset_in_vp < vp) {
    org_view.SetScrollY(org_view.CursorVisualRow() - loc.offset_in_vp, cw, vp);
  }
  const int line = org_view.LineForByte(target_byte);
  for (const auto& l : org_view.LinksAtLine(line)) {
    if (target_byte >= l.start_byte && target_byte < l.end_byte) {
      org_view.SelectLinkAt(line, l.start_byte);
      break;
    }
  }
  return true;
}

bool DocViewController::Impl::PopJumpHistory() {
  while (!jump_history.empty()) {
    const JumpLocation loc = std::move(jump_history.back());
    jump_history.pop_back();
    if (RestoreJumpLocation(loc)) return true;
  }
  return false;
}

void DocViewController::Impl::JumpToInternalNode(const std::string& target_id,
                                                 uint32_t origin_byte) {
  JumpLocation origin = CaptureJumpLocation({}, origin_byte);
  if ((thread_mode || !narrow_root_id.empty()) && !FindSegment(target_id)) {
    WidenToFullDocument();
  }
  if (JumpToNodeTop(target_id)) {
    PushJumpLocation(std::move(origin));
  }
}

void DocViewController::Impl::FollowFootnote(const ftxui_org::LinkSpan& link) {
  if (link.kind == ftxui_org::LinkKind::FootnoteDef && !jump_history.empty() &&
      jump_history.back().footnote_name == link.target) {
    const JumpLocation loc = std::move(jump_history.back());
    jump_history.pop_back();
    if (RestoreJumpLocation(loc)) return;
  }
  const auto want_kind = (link.kind == ftxui_org::LinkKind::FootnoteRef)
                             ? ftxui_org::LinkKind::FootnoteDef
                             : ftxui_org::LinkKind::FootnoteRef;
  auto find_in = [&](const ftxui_org::OrgSnapshot& snap)
      -> std::optional<ftxui_org::LinkSpan> {
    for (const auto& cand : snap.links) {
      if (cand.kind == want_kind && cand.target == link.target) return cand;
    }
    return std::nullopt;
  };
  JumpLocation origin = CaptureJumpLocation(
      link.kind == ftxui_org::LinkKind::FootnoteRef ? link.target
                                                    : std::string{},
      link.start_byte);
  auto found = find_in(org_view.Snapshot());
  if (!found && (thread_mode || !narrow_root_id.empty())) {
    ftxui_org::OrgSyntax full_syntax;
    full_syntax.Parse(doc.raw_source);
    if (find_in(full_syntax.Snapshot()).has_value()) {
      WidenToFullDocument();
      found = find_in(org_view.Snapshot());
    }
  }
  if (!found) {
    SetNote("missing: fn:" + link.target);
    return;
  }
  const int cw = ContentWidth();
  const int vp = PaneRows();
  if (org_view.RevealAndJumpToByte(found->start_byte, cw, vp)) {
    org_view.SetScrollY(org_view.CursorVisualRow(), cw, vp);
    org_view.SelectLinkAt(found->line, found->start_byte);
    PushJumpLocation(std::move(origin));
  }
}

void DocViewController::Impl::RefreshSparseMatches() {
  if (!filter_active || thread_mode) {
    return;
  }
  const std::string prev_match =
      (filter_idx >= 0 &&
       filter_idx < static_cast<int>(filter_match_ids.size()))
          ? filter_match_ids[static_cast<size_t>(filter_idx)]
          : std::string{};
  const auto parsed = org::ParseSparseQuery(filter_query);
  if (parsed.Empty()) {
    filter_match_ids.clear();
    filter_idx = -1;
    org_view.ClearHighlightedLines();
    return;
  }
  const auto res = org::EvaluateSparseTree(doc, parsed, CurrentScopeRoots());
  filter_match_ids = res.matched_ids;
  std::unordered_set<int> hl_lines;
  for (const auto& seg : segments) {
    if (res.matched_set.contains(seg.node_id)) {
      hl_lines.insert(
          org_view.LineForByte(static_cast<uint32_t>(seg.view_start)));
    }
  }
  org_view.SetHighlightedLines(std::move(hl_lines));
  if (filter_match_ids.empty()) {
    filter_idx = -1;
  } else if (!prev_match.empty()) {
    auto it = std::ranges::find(filter_match_ids, prev_match);
    filter_idx =
        (it != filter_match_ids.end())
            ? static_cast<int>(it - filter_match_ids.begin())
            : std::clamp(filter_idx, 0,
                         static_cast<int>(filter_match_ids.size()) - 1);
  } else {
    filter_idx = 0;
  }
}

void DocViewController::Impl::ApplySparseFilter(std::string_view raw_query,
                                                bool jump_first) {
  if (thread_mode) {
    return;
  }
  const auto parsed = org::ParseSparseQuery(raw_query);
  if (parsed.Empty()) {
    ApplyFoldSets(saved_folded_before_filter, saved_body_folded_before_filter);
    filter_match_ids.clear();
    filter_idx = -1;
    org_view.ClearHighlightedLines();
    return;
  }
  const auto res = org::EvaluateSparseTree(doc, parsed, CurrentScopeRoots());
  ApplyFoldSets(res.folded_ids, res.body_folded_ids);
  std::unordered_set<int> hl_lines;
  for (const auto& seg : segments) {
    if (res.matched_set.contains(seg.node_id)) {
      hl_lines.insert(
          org_view.LineForByte(static_cast<uint32_t>(seg.view_start)));
    }
  }
  org_view.SetHighlightedLines(std::move(hl_lines));
  filter_match_ids = res.matched_ids;
  if (filter_match_ids.empty()) {
    filter_idx = -1;
    return;
  }
  if (jump_first) {
    filter_idx = 0;
    JumpToNodeTop(filter_match_ids[0]);
  } else {
    filter_idx = std::clamp(filter_idx, 0,
                            static_cast<int>(filter_match_ids.size()) - 1);
  }
}

void DocViewController::Impl::ExitSparseFilter(bool restore_folds) {
  const std::string cur = ActiveNodeId();
  const int prev_scroll = org_view.ScrollY();
  const int prev_offset_in_vp = org_view.CursorVisualRow() - prev_scroll;
  const auto saved_folded = std::move(saved_folded_before_filter);
  const auto saved_body_folded = std::move(saved_body_folded_before_filter);
  saved_folded_before_filter.clear();
  saved_body_folded_before_filter.clear();
  filter_active = false;
  filter_query.clear();
  filter_match_ids.clear();
  filter_idx = -1;
  org_view.ClearHighlightedLines();
  if (!restore_folds || thread_mode) {
    org_view.ClearBodyFoldedLines();
    return;
  }
  ApplyFoldSets(saved_folded, saved_body_folded);
  const int cw = ContentWidth();
  const int vp = PaneRows();
  if (!cur.empty()) {
    std::string anchor = cur;
    std::string walk = cur;
    std::unordered_set<std::string> seen;
    while (!walk.empty() && seen.insert(walk).second) {
      const auto* node = doc.Find(walk);
      if (!node || node->parent_id.empty()) break;
      const std::string& pid = node->parent_id;
      if (!FindSegment(pid)) break;
      if (saved_folded.contains(pid)) anchor = pid;
      walk = pid;
    }
    if (const auto* seg = FindSegment(anchor)) {
      org_view.RevealAndJumpToByte(static_cast<uint32_t>(seg->view_start), cw,
                                   vp);
      const int target_scroll =
          (prev_offset_in_vp >= 0 && prev_offset_in_vp < vp)
              ? (org_view.CursorVisualRow() - prev_offset_in_vp)
              : prev_scroll;
      org_view.SetScrollY(target_scroll, cw, vp);
    }
  }
}

bool DocViewController::Impl::EnsureSearchIndexFresh() {
  const std::string_view src = org_view.Snapshot().source;
  if (search_index.MatchesSource(src)) {
    return false;
  }
  search_index = BuildFoldedSearchIndex(src);
  return true;
}

std::unordered_set<std::string> DocViewController::MergeFoldedForWiden() {
  return impl_->MergeFoldedForWiden();
}
void DocViewController::NarrowToNode(const std::string& node_id) {
  if (node_id.empty() || !impl_->doc.Find(node_id)) return;
  auto folded = impl_->thread_mode ? std::unordered_set<std::string>{}
                                   : impl_->SnapshotFoldedNodeIds();
  if (impl_->narrow_root_id.empty()) {
    impl_->saved_folded_outside_narrow = folded;
  }
  impl_->thread_mode = false;
  impl_->thread_root_target.clear();
  folded.erase(node_id);
  impl_->narrow_root_id = node_id;
  impl_->LoadIntoView(false, folded);
  impl_->JumpToNodeTop(node_id);
}
void DocViewController::WidenToFullDocument() { impl_->WidenToFullDocument(); }

std::string DocViewController::ActiveNodeId() const {
  return impl_->ActiveNodeId();
}
bool DocViewController::CursorInPreamble() const {
  return impl_->CursorInPreamble();
}

bool DocViewController::JumpToNode(std::string_view id) {
  return impl_->JumpToNode(id);
}
bool DocViewController::JumpToNodeTop(std::string_view id) {
  return impl_->JumpToNodeTop(id);
}
CursorAnchor DocViewController::CaptureCursorAnchor() {
  return impl_->CaptureCursorAnchor();
}
void DocViewController::RestoreCursorAnchor(const CursorAnchor& anchor) {
  impl_->RestoreCursorAnchor(anchor);
}
JumpLocation DocViewController::CaptureJumpLocation(
    std::string footnote_name,
    std::optional<uint32_t> explicit_byte) const {
  return impl_->CaptureJumpLocation(std::move(footnote_name), explicit_byte);
}
void DocViewController::PushJumpLocation(JumpLocation loc) {
  impl_->PushJumpLocation(std::move(loc));
}
bool DocViewController::PopJumpHistory() { return impl_->PopJumpHistory(); }
void DocViewController::JumpToInternalNode(const std::string& target_id,
                                           uint32_t origin_byte) {
  impl_->JumpToInternalNode(target_id, origin_byte);
}
void DocViewController::FollowFootnote(const ftxui_org::LinkSpan& link) {
  impl_->FollowFootnote(link);
}
bool DocViewController::TryCopySelectedUrl() {
  const auto link = impl_->org_view.SelectedLinkAtCursor();
  if (!link || link->kind != ftxui_org::LinkKind::Url) return false;
  impl_->internal_clipboard = link->target;
  WriteClipboardText(link->target);
  impl_->SetNote(impl_->TrKey(TextKey::NoteCopied));
  return true;
}

void DocViewController::BeginSparseFilterPrompt(bool& was_active_out,
                                                std::string& prev_query_out) {
  was_active_out = impl_->filter_active;
  prev_query_out = impl_->filter_query;
  if (!impl_->filter_active) {
    impl_->saved_folded_before_filter = impl_->SnapshotFoldedNodeIds();
    impl_->saved_body_folded_before_filter = impl_->SnapshotBodyFoldedNodeIds();
  }
}
void DocViewController::ApplySparseFilter(std::string_view raw_query,
                                          bool jump_first) {
  impl_->ApplySparseFilter(raw_query, jump_first);
}
void DocViewController::CommitSparseFilter(std::string_view raw_query) {
  const auto parsed = org::ParseSparseQuery(raw_query);
  if (parsed.Empty()) {
    impl_->ExitSparseFilter(/*restore_folds=*/true);
  } else {
    impl_->filter_active = true;
    impl_->filter_query = std::string(raw_query);
    impl_->ApplySparseFilter(raw_query, /*jump_first=*/true);
  }
}
void DocViewController::CancelSparseFilterPrompt(
    bool was_active,
    const std::string& prev_query) {
  if (was_active) {
    impl_->filter_active = true;
    impl_->filter_query = prev_query;
    impl_->ApplySparseFilter(prev_query, /*jump_first=*/false);
  } else {
    impl_->ExitSparseFilter(/*restore_folds=*/true);
  }
}
void DocViewController::ExitSparseFilter(bool restore_folds) {
  impl_->ExitSparseFilter(restore_folds);
}
bool DocViewController::StepSparseMatch(int delta) {
  if (!impl_->filter_active || impl_->filter_match_ids.empty()) return false;
  const int n = static_cast<int>(impl_->filter_match_ids.size());
  impl_->filter_idx = (impl_->filter_idx < 0)
                          ? (delta > 0 ? 0 : n - 1)
                          : (impl_->filter_idx + delta % n + n) % n;
  return impl_->JumpToNodeTop(
      impl_->filter_match_ids[static_cast<size_t>(impl_->filter_idx)]);
}

void DocViewController::UpdateSearch(std::string_view query, bool jump_first) {
  impl_->search_query = std::string(query);
  if (impl_->search_query.empty()) {
    impl_->search_hits.clear();
    impl_->search_idx = -1;
    return;
  }
  (void)impl_->EnsureSearchIndexFresh();
  impl_->search_hits =
      FindMatchesInIndex(impl_->search_index, impl_->search_query);
  if (impl_->search_hits.empty()) {
    impl_->search_idx = -1;
    return;
  }
  if (jump_first) {
    impl_->search_idx = 0;
    impl_->org_view.RevealAndJumpToByte(impl_->search_hits[0],
                                        impl_->ContentWidth(),
                                        impl_->PaneRows());
  }
}
void DocViewController::ClearSearch() noexcept { impl_->ClearSearchState(); }
bool DocViewController::StepSearchHit(int delta) {
  if (impl_->search_query.empty()) return false;
  if (impl_->EnsureSearchIndexFresh()) {
    impl_->search_hits =
        FindMatchesInIndex(impl_->search_index, impl_->search_query);
  }
  if (impl_->search_hits.empty()) {
    impl_->search_idx = -1;
    return false;
  }
  const int n = static_cast<int>(impl_->search_hits.size());
  impl_->search_idx = (impl_->search_idx < 0)
                          ? (delta > 0 ? 0 : n - 1)
                          : (impl_->search_idx + delta % n + n) % n;
  return impl_->org_view.RevealAndJumpToByte(
      impl_->search_hits[static_cast<size_t>(impl_->search_idx)],
      impl_->ContentWidth(), impl_->PaneRows());
}

void DocViewController::ToggleThreadModeAtCursor() {
  const std::string cur = impl_->ActiveNodeId();
  if (impl_->filter_active) {
    impl_->ExitSparseFilter(/*restore_folds=*/false);
  }
  impl_->thread_mode = !impl_->thread_mode;
  impl_->thread_root_target = cur;
  impl_->narrow_root_id.clear();
  impl_->saved_folded_outside_narrow.clear();
  ClearSearch();
  impl_->LoadIntoView(false, {});
  impl_->JumpToNode(cur);
}

void DocViewController::ToggleNarrowAtCursor() {
  const std::string cur = impl_->ActiveNodeId();
  ClearSearch();
  if (!impl_->narrow_root_id.empty()) {
    if (impl_->filter_active) {
      std::unordered_set<std::string> in_narrow;
      for (const auto& seg : impl_->segments) {
        in_narrow.insert(seg.node_id);
      }
      for (const auto& id : impl_->saved_folded_outside_narrow) {
        if (!in_narrow.contains(id)) {
          impl_->saved_folded_before_filter.insert(id);
        }
      }
      impl_->saved_folded_outside_narrow.clear();
      impl_->narrow_root_id.clear();
      impl_->LoadIntoView(false, impl_->saved_folded_before_filter);
      impl_->ApplySparseFilter(impl_->filter_query, /*jump_first=*/false);
    } else {
      const auto restored = impl_->MergeFoldedForWiden();
      impl_->narrow_root_id.clear();
      impl_->LoadIntoView(false, restored);
    }
    if (!cur.empty()) {
      impl_->JumpToNode(cur);
    }
  } else if (!cur.empty() && impl_->doc.Find(cur)) {
    auto current_folded =
        impl_->thread_mode
            ? std::unordered_set<std::string>{}
            : (impl_->filter_active ? impl_->saved_folded_before_filter
                                    : impl_->SnapshotFoldedNodeIds());
    impl_->thread_mode = false;
    impl_->saved_folded_outside_narrow = current_folded;
    current_folded.erase(cur);
    impl_->narrow_root_id = cur;
    impl_->LoadIntoView(false, current_folded);
    if (impl_->filter_active) {
      impl_->ApplySparseFilter(impl_->filter_query, /*jump_first=*/false);
    }
    impl_->JumpToNode(cur);
  }
}

void DocViewController::StepArrowLeft() {
  const int cw = impl_->ContentWidth();
  const int vp = impl_->PaneRows();
  if (impl_->org_view.CycleLinkAtCursor(-1, cw, vp)) return;
  const int cur_line = impl_->org_view.CursorSourceLine();
  if (impl_->org_view.IsLineBodyFolded(cur_line)) {
    impl_->org_view.SetLineFolded(cur_line, true);
    return;
  }
  if (!impl_->org_view.IsLineFolded(cur_line) &&
      impl_->org_view.ToggleFoldAtLine(cur_line)) {
    return;
  }
  const std::string cur = impl_->ActiveNodeId();
  if (const auto* n = impl_->doc.Find(cur)) {
    const auto* seg = impl_->FindSegment(cur);
    const int head_line =
        seg ? impl_->org_view.LineForByte(static_cast<uint32_t>(seg->view_start))
            : cur_line;
    if (cur_line > head_line) {
      impl_->JumpToNode(cur);
    } else if (!n->parent_id.empty()) {
      impl_->JumpToNode(n->parent_id);
    }
  }
}

void DocViewController::StepArrowRight() {
  const int cw = impl_->ContentWidth();
  const int vp = impl_->PaneRows();
  if (impl_->org_view.CycleLinkAtCursor(1, cw, vp)) return;
  const int cur_line = impl_->org_view.CursorSourceLine();
  if ((impl_->org_view.IsLineFolded(cur_line) ||
       impl_->org_view.IsLineBodyFolded(cur_line)) &&
      impl_->org_view.ToggleFoldAtLine(cur_line)) {
    return;
  }
  const std::string cur = impl_->ActiveNodeId();
  if (const auto* n = impl_->doc.Find(cur); n && !n->children.empty()) {
    impl_->JumpToNode(n->children.front());
  }
}

}  // namespace orgness::ui
