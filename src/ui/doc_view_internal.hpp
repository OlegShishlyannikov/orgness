#pragma once

#include "ui/doc_view_controller.hpp"

#include "ui/ftxui_factories.hpp"
#include "ui/platform_io.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace orgness::ui {

struct EditableRegion {
  bool valid = false;
  std::string root_id;
  size_t consumed = 0;
  uint32_t edit_start = 0;
  uint32_t edit_end = 0;
  bool inserted_nl = false;
  uint32_t sep_pos = 0;
};

struct DocViewController::Impl {
  org::OrgDocument& doc;
  ViewerOptions& options;
  DocViewHost host;

  ftxui_org::OrgViewModel org_view;
  ftxui_org::OrgViewCallbacks org_callbacks;
  ftxui::Component org_component;
  org::DocHistory doc_history;
  std::vector<SourceSegment> segments;

  uint64_t doc_revision = 1;
  std::string last_disk_content;
  std::string last_clean_disk_content;
  bool dirty = false;
  bool external_conflict = false;

  bool show_properties = false;
  bool show_thinking = false;

  bool thread_mode = false;
  std::string thread_root_target;
  std::string narrow_root_id;
  std::unordered_set<std::string> saved_folded_outside_narrow;
  bool last_loaded_thread_mode = false;
  std::string last_loaded_narrow_root_id;

  bool filter_active = false;
  std::string filter_query;
  std::vector<std::string> filter_match_ids;
  int filter_idx = -1;
  std::unordered_set<std::string> saved_folded_before_filter;
  std::unordered_set<std::string> saved_body_folded_before_filter;

  std::string search_query;
  std::vector<uint32_t> search_hits;
  int search_idx = -1;
  FoldedSearchIndex search_index;

  std::vector<std::string> marked_ids;
  std::vector<JumpLocation> jump_history;

  bool edit_mode = false;
  int edit_mode_col = 0;
  std::string internal_clipboard;

  bool inline_edit_preamble = false;
  std::string inline_edit_node_id;
  size_t inline_edit_consumed_children = 0;
  std::string inline_edit_initial_text;
  uint32_t inline_edit_start = 0;
  uint32_t inline_edit_sep_pos = 0;
  bool inline_inserted_nl = false;
  std::unordered_set<std::string> inline_edit_folded;
  std::unordered_set<std::string> inline_edit_body_folded;
  std::vector<org::InnerFoldState> inline_edit_inner_folds;

  std::string draft_new_node_id;
  std::optional<org::DocSnapshot> draft_undo_before;

  bool checkbox_tx_pending = false;
  org::DocSnapshot checkbox_tx_before;
  bool history_dirty = false;
  std::filesystem::path migrated_legacy_undo_path;

  // Small LRU cache of parsed OrgDocuments keyed by content SHA-256 so live
  // previewing in Alt+Z undo-tree avoids reparsing recently visited states.
  struct ParsedCacheEntry {
    std::string sha256;
    org::OrgDocument doc;
  };
  static constexpr size_t kMaxParsedCache = 8;
  std::deque<ParsedCacheEntry> parsed_doc_cache;

  // Workspace file cache for @path autocomplete (refreshed every 3 seconds).
  std::filesystem::path completion_cached_cwd;
  std::chrono::steady_clock::time_point completion_cache_ts{};
  std::vector<std::string> completion_cached_files;

  Impl(org::OrgDocument& d, ViewerOptions& opts, DocViewHost h)
      : doc(d),
        options(opts),
        host(std::move(h)),
        last_disk_content(d.raw_disk_source.empty() ? d.raw_source
                                                    : d.raw_disk_source),
        last_clean_disk_content(d.raw_source) {
    doc_history.Reset(doc.raw_source, std::nullopt, /*saved_to_disk=*/true);
    WireCallbacks();
  }

  int ContentWidth() const {
    return host.content_width ? std::max(1, host.content_width()) : 80;
  }

  int PaneRows() const {
    return host.pane_rows ? std::max(1, host.pane_rows()) : 24;
  }

  std::string TrKey(TextKey k) const {
    return host.tr ? host.tr(k) : std::string(Tr(Lang::En, k));
  }

  void SetNote(std::string note) const {
    if (host.set_note) {
      host.set_note(std::move(note));
    }
  }

  void NotifyDocChanged() {
    ++doc_revision;
    if (host.on_document_changed) {
      host.on_document_changed();
    }
  }

  std::filesystem::path SessionDir() const {
    return options.file_path.empty() ? std::filesystem::path{}
                                     : options.file_path.parent_path();
  }

  std::filesystem::path EffectiveCwd() const {
    return org::ResolveSessionCwd(doc, SessionDir(), host.startup_cwd);
  }

  const SourceSegment* FindSegment(std::string_view id) const {
    auto it = std::ranges::find(segments, id, &SourceSegment::node_id);
    return (it == segments.end()) ? nullptr : &(*it);
  }

  void ClearSearchState() noexcept {
    search_query.clear();
    search_hits.clear();
    search_idx = -1;
    search_index.Clear();
  }

  // Core view sync, callbacks, and overlay (doc_view_controller.cpp).
  std::unordered_set<std::string> SnapshotFoldedNodeIds() const;
  std::unordered_set<std::string> SnapshotBodyFoldedNodeIds() const;
  std::vector<org::InnerFoldState> SnapshotInnerFolds() const;
  void RestoreInnerFolds(const std::vector<org::InnerFoldState>& states,
                         std::string_view skip_node_id);
  void ApplyFoldSets(const std::unordered_set<std::string>& folded_ids,
                     const std::unordered_set<std::string>& body_folded_ids);
  void RefreshReadonlyHeadlines();
  void RefreshErrorLines();
  bool LoadIntoViewImpl(
      bool use_initial_collapsed,
      const std::unordered_set<std::string>& preserve_folded,
      std::optional<size_t> extra_nl_at = std::nullopt,
      bool preserve_scroll = true);
  void LoadIntoView(bool use_initial_collapsed,
                    const std::unordered_set<std::string>& preserve_folded);
  void MaybePromptCreateCwd(const std::string& prev_cwd_raw);
  void WireCallbacks();
  ActiveGuideOverlay ComputeActiveGuideOverlay();

  // Navigation, narrow/thread, sparse filter, search (doc_view_navigation.cpp).
  std::string ActiveNodeId() const;
  bool CursorInPreamble() const;
  std::vector<std::string> CurrentScopeRoots() const;
  std::unordered_set<std::string> MergeFoldedForWiden();
  bool JumpToNode(std::string_view id);
  bool JumpToNodeTop(std::string_view id);
  CursorAnchor CaptureCursorAnchor();
  void RestoreCursorAnchor(const CursorAnchor& a);
  JumpLocation CaptureJumpLocation(
      std::string footnote_name,
      std::optional<uint32_t> explicit_byte) const;
  void PushJumpLocation(JumpLocation loc);
  void WidenToFullDocument();
  bool RestoreJumpLocation(const JumpLocation& loc);
  bool PopJumpHistory();
  void JumpToInternalNode(const std::string& target_id, uint32_t origin_byte);
  void FollowFootnote(const ftxui_org::LinkSpan& link);
  void RefreshSparseMatches();
  void ApplySparseFilter(std::string_view raw_query, bool jump_first);
  void ExitSparseFilter(bool restore_folds);
  bool EnsureSearchIndexFresh();

  // Inline edit (doc_view_inline_edit.cpp).
  void UnfoldConsumedRawChildren(
      const std::string& root_id,
      size_t consumed,
      std::unordered_set<std::string>* drop_folded = nullptr,
      std::unordered_set<std::string>* drop_body_folded = nullptr,
      uint32_t shift_after = std::numeric_limits<uint32_t>::max(),
      uint32_t shift_bytes = 0);
  EditableRegion ResolveEditableRegion(const std::string& cur_id,
                                       bool insert_nl_if_empty);
  EditableRegion ResolvePreambleRegion() const;
  void StartInlineEditWithRegion(
      bool in_preamble,
      const EditableRegion& region,
      std::unordered_set<std::string> pre_folded,
      std::unordered_set<std::string> pre_body_folded,
      std::vector<org::InnerFoldState> pre_inner_folds);
  void BeginInlineEdit();
  void OpenNewDraftInline(
      const std::string& node_id,
      org::DocSnapshot before,
      const std::unordered_set<std::string>& preserve_folded);
  void SyncInlineEditToCursor(int preferred_col);
  bool TryBeginInlineEditAtVisualPos(int visual_row, int col);
  bool CommitInlineEdit();

  // Undo/redo & tree mutations (doc_view_mutations.cpp).
  org::DocSnapshot CaptureDocSnapshot() const;
  org::ViewCursorState CaptureViewCursorState() const;
  void RestoreDocSnapshot(org::DocSnapshot target);
  void ApplyHistoryStep(const org::UndoStepResult& step);
  void RecordEdit(org::DocSnapshot before,
                  org::EditKind kind,
                  std::string label);
  bool PreviewHistoryNode(org::UndoNodeId target_id);
  void LoadPersistentUndoTree();
  void SavePersistentUndoTree();
  void FlushPendingCheckboxTx();
};

}  // namespace orgness::ui
