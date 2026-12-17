#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "ftxui-kitty/component/component.hpp"
#include "ftxui-org/org_view.hpp"
#include "org/doc_history.hpp"
#include "org/document.hpp"
#include "org/schedule.hpp"
#include "ui/editor_controller.hpp"
#include "ui/i18n.hpp"
#include "ui/viewer_app.hpp"

namespace orgness::ui {

struct SourceSegment {
  std::string node_id;
  size_t view_start = 0;
  size_t doc_start = 0;
  size_t length = 0;
};

struct JumpLocation {
  std::string node_id;
  size_t rel_byte = 0;
  int offset_in_vp = 0;
  std::string narrow_root_id;
  bool thread_mode = false;
  std::string thread_root_target;
  std::string footnote_name;
};

struct CursorAnchor {
  std::string node_id;
  size_t rel_byte = 0;
  int offset_in_vp = 0;
  int scroll_y = 0;
};

// Host callbacks injected into DocViewController (DIP: keeps controller
// decoupled from ViewerApp, ModalStack, MediaController, and TTY screen).
struct DocViewHost {
  std::function<int()> content_width = {};
  std::function<int()> pane_rows = {};
  std::function<bool()> is_focused = {};
  std::function<std::string(TextKey)> tr = {};
  std::function<void(std::string)> set_note = {};
  std::function<void()> on_document_changed = {};
  std::function<void(const std::filesystem::path&, int line, int col)>
      on_open_file_editor = {};
  std::function<void(const std::filesystem::path&, const std::string& mime)>
      on_open_media = {};
  std::function<void(const std::filesystem::path&)> on_prompt_create_cwd = {};
  std::function<void(const std::filesystem::path& new_base_dir)>
      on_session_dir_changed = {};
  std::filesystem::path startup_cwd = {};
  bool kitty_active = false;
};

// PIMPL controller encapsulating OrgViewModel, segment mapping, undo/redo,
// fold/narrow/thread/filter/search state, inline edit, jump history,
// completion provider, atomic save, and session switching.
class DocViewController {
 public:
  DocViewController(org::OrgDocument& doc,
                    ViewerOptions& options,
                    DocViewHost host);
  ~DocViewController();

  DocViewController(const DocViewController&) = delete;
  DocViewController& operator=(const DocViewController&) = delete;
  DocViewController(DocViewController&&) noexcept;
  DocViewController& operator=(DocViewController&&) noexcept;

  // Core accessors.
  [[nodiscard]] org::OrgDocument& Doc() noexcept;
  [[nodiscard]] const org::OrgDocument& Doc() const noexcept;
  [[nodiscard]] ViewerOptions& Options() noexcept;
  [[nodiscard]] const ViewerOptions& Options() const noexcept;
  [[nodiscard]] ftxui_org::OrgViewModel& ViewModel() noexcept;
  [[nodiscard]] const ftxui_org::OrgViewModel& ViewModel() const noexcept;
  [[nodiscard]] ftxui::Component ViewComponent() const;
  [[nodiscard]] org::DocHistory& History() noexcept;

  [[nodiscard]] std::filesystem::path SessionDir() const;
  [[nodiscard]] std::filesystem::path EffectiveCwd() const;
  [[nodiscard]] uint64_t DocRevision() const noexcept;
  void BumpRevision() noexcept;

  // Document dirty/conflict flags.
  [[nodiscard]] bool Dirty() const noexcept;
  void SetDirty(bool v) noexcept;
  void SyncDirtyWithDisk() noexcept;
  [[nodiscard]] bool ExternalConflict() const noexcept;
  void SetExternalConflict(bool v) noexcept;
  [[nodiscard]] const std::string& LastDiskContent() const noexcept;
  void SetLastDiskContent(std::string raw_disk_content,
                          std::string clean_disk_content = {});

  // Edit/view mode state.
  [[nodiscard]] bool EditMode() const noexcept;
  void SetEditMode(bool v) noexcept;
  [[nodiscard]] int EditModeCol() const noexcept;
  void SetEditModeCol(int col) noexcept;

  [[nodiscard]] bool ThreadMode() const noexcept;
  [[nodiscard]] const std::string& ThreadRootTarget() const noexcept;
  void SetThreadMode(bool enabled, std::string target = {});

  [[nodiscard]] const std::string& NarrowRootId() const noexcept;
  void ClearNarrow() noexcept;
  [[nodiscard]] std::unordered_set<std::string> MergeFoldedForWiden();
  void NarrowToNode(const std::string& node_id);
  void WidenToFullDocument();

  [[nodiscard]] bool FilterActive() const noexcept;
  [[nodiscard]] const std::string& FilterQuery() const noexcept;
  [[nodiscard]] int FilterIdx() const noexcept;
  [[nodiscard]] const std::vector<std::string>& FilterMatchIds() const noexcept;

  [[nodiscard]] const std::string& SearchQuery() const noexcept;
  [[nodiscard]] const std::vector<uint32_t>& SearchHits() const noexcept;
  [[nodiscard]] int SearchIdx() const noexcept;

  [[nodiscard]] std::vector<std::string>& MarkedIds() noexcept;
  [[nodiscard]] const std::vector<std::string>& MarkedIds() const noexcept;

  [[nodiscard]] bool ShowProperties() const noexcept;
  [[nodiscard]] bool ShowThinking() const noexcept;
  void ToggleProperties();
  void ToggleThinking();

  [[nodiscard]] std::string& InternalClipboard() noexcept;

  // Segment & cursor queries.
  [[nodiscard]] const std::vector<SourceSegment>& Segments() const noexcept;
  [[nodiscard]] const SourceSegment* FindSegment(std::string_view id) const;
  [[nodiscard]] std::string ActiveNodeId() const;
  [[nodiscard]] bool CursorInPreamble() const;

  // Fold & view sync.
  [[nodiscard]] std::unordered_set<std::string> SnapshotFoldedNodeIds() const;
  [[nodiscard]] std::unordered_set<std::string> SnapshotBodyFoldedNodeIds()
      const;
  [[nodiscard]] std::vector<org::InnerFoldState> SnapshotInnerFolds() const;
  void ApplyFoldSets(const std::unordered_set<std::string>& folded_ids,
                     const std::unordered_set<std::string>& body_folded_ids);
  void RestoreInnerFolds(const std::vector<org::InnerFoldState>& states,
                         std::string_view skip_node_id = {});
  void RefreshReadonlyHeadlines();
  void LoadIntoView(
      bool use_initial_collapsed,
      const std::unordered_set<std::string>& preserve_folded = {});

  // Navigation & anchors.
  bool JumpToNode(std::string_view id);
  bool JumpToNodeTop(std::string_view id);
  [[nodiscard]] CursorAnchor CaptureCursorAnchor();
  void RestoreCursorAnchor(const CursorAnchor& anchor);
  [[nodiscard]] JumpLocation CaptureJumpLocation(
      std::string footnote_name = {},
      std::optional<uint32_t> explicit_byte = std::nullopt) const;
  void PushJumpLocation(JumpLocation loc);
  bool PopJumpHistory();
  void JumpToInternalNode(const std::string& target_id, uint32_t origin_byte);
  void FollowFootnote(const ftxui_org::LinkSpan& link);
  bool TryCopySelectedUrl();

  // Undo / redo snapshots & branching undo-tree.
  [[nodiscard]] org::DocSnapshot CaptureDocSnapshot() const;
  [[nodiscard]] org::ViewCursorState CaptureViewCursorState() const;
  void RestoreDocSnapshot(org::DocSnapshot target);
  void RecordEdit(org::DocSnapshot before,
                  org::EditKind kind,
                  std::string label = {});
  bool PreviewHistoryNode(org::UndoNodeId target_id);
  void LoadPersistentUndoTree();
  void SavePersistentUndoTree();
  void MarkHistoryDirty() noexcept;
  bool Undo(bool blocked_by_llm);
  bool Redo(bool blocked_by_llm);
  void FlushPendingCheckboxTx();

  // Sparse filter & search.
  void BeginSparseFilterPrompt(bool& was_active_out,
                               std::string& prev_query_out);
  void ApplySparseFilter(std::string_view raw_query, bool jump_first);
  void CommitSparseFilter(std::string_view raw_query);
  void CancelSparseFilterPrompt(bool was_active,
                                const std::string& prev_query);
  void ExitSparseFilter(bool restore_folds);
  bool StepSparseMatch(int delta);
  void UpdateSearch(std::string_view query, bool jump_first);
  void ClearSearch() noexcept;
  bool StepSearchHit(int delta);

  // Inline editing.
  [[nodiscard]] const std::string& InlineEditNodeId() const noexcept;
  [[nodiscard]] bool InlineEditPreamble() const noexcept;
  void StartDraftTracking(std::string node_id, org::DocSnapshot before);
  void ClearDraftTracking();
  [[nodiscard]] std::optional<org::DocSnapshot> ReleaseDraftUndoBefore();
  void BeginInlineEdit();
  void OpenNewDraftInline(
      const std::string& node_id,
      org::DocSnapshot before,
      const std::unordered_set<std::string>& preserve_folded);
  void SyncInlineEditToCursor(int preferred_col);
  bool TryBeginInlineEditAtVisualPos(int visual_row, int col);
  bool CommitInlineEdit();
  bool ToggleCheckboxAtCursor();

  // Tree editing & navigation commands.
  void ToggleThreadModeAtCursor();
  void ToggleNarrowAtCursor();
  bool DeleteActiveSubtree(
      const std::function<bool(std::string_view)>& is_node_running);
  bool MoveOrPromoteDemoteSubtree(int move_delta, bool promote, bool demote);
  void StepArrowLeft();
  void StepArrowRight();
  void CycleTodoAtCursor();
  void ToggleTagAtCursor(std::string_view tag);
  void ApplyProfileSelection(int scope,
                             const std::string& target_id,
                             std::string_view profile_name);
  void CommitScheduleChange(const std::string& target_id,
                            int kind,
                            const std::optional<org::OrgTimestamp>& ts);

  // Fast incremental live-streaming update for an assistant node.
  bool ApplyAssistantLiveUpdate(const std::string& assistant_node_id,
                                size_t old_len,
                                const std::string& formatted,
                                std::ptrdiff_t delta);

  // External editor / Babel commits.
  void ApplyExternalEditorCommit(const EditorTempCommit& commit);
  void ApplyBabelCompleted(const BabelCompleted& done);

  // CWD check, save, and session switch.
  void MaybePromptCreateCwd(const std::string& prev_cwd_raw);
  bool SaveDocument(bool force);
  bool SwitchSessionFile(const std::filesystem::path& next_path,
                         const std::string& jump_id,
                         bool blocked_by_active_work);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace orgness::ui
