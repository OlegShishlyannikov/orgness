#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "org/document.hpp"
#include "util/diff.hpp"

namespace orgness::org {

using UndoNodeId = uint64_t;
inline constexpr UndoNodeId kInvalidUndoNodeId = 0;

struct InnerFoldState {
  std::string node_id;
  int rel_line = 0;
  bool folded = false;
};

struct ViewCursorState {
  std::string cursor_node_id;
  int cursor_rel_line = 0;
  int scroll_y = 0;
  int offset_in_vp = 0;
  std::unordered_set<std::string> folded_ids;
  std::unordered_set<std::string> body_folded_ids;
  std::vector<InnerFoldState> inner_folds;
  std::vector<std::string> marked_ids;
  std::string narrow_root_id;
  std::unordered_set<std::string> saved_folded_outside_narrow;
  bool thread_mode = false;
  std::string thread_root_target;
  bool has_fold_state = true;
};

struct DocSnapshot {
  OrgDocument doc;
  std::string cursor_node_id;
  int cursor_rel_line = 0;
  int scroll_y = 0;
  int offset_in_vp = 0;
  std::unordered_set<std::string> folded_ids;
  std::unordered_set<std::string> body_folded_ids;
  std::vector<InnerFoldState> inner_folds;
  std::vector<std::string> marked_ids;
  std::string narrow_root_id;
  std::unordered_set<std::string> saved_folded_outside_narrow;
  bool thread_mode = false;
  std::string thread_root_target;

  [[nodiscard]] ViewCursorState ExtractViewState() const {
    return ViewCursorState{
        .cursor_node_id = cursor_node_id,
        .cursor_rel_line = cursor_rel_line,
        .scroll_y = scroll_y,
        .offset_in_vp = offset_in_vp,
        .folded_ids = folded_ids,
        .body_folded_ids = body_folded_ids,
        .inner_folds = inner_folds,
        .marked_ids = marked_ids,
        .narrow_root_id = narrow_root_id,
        .saved_folded_outside_narrow = saved_folded_outside_narrow,
        .thread_mode = thread_mode,
        .thread_root_target = thread_root_target,
    };
  }
};

enum class EditKind : uint8_t {
  Initial,
  InlineEdit,
  ExternalEditor,
  DeleteSubtree,
  MoveSubtree,
  PromoteDemote,
  TodoCycle,
  TagToggle,
  ScheduleEdit,
  PropertyEdit,
  Rename,
  Checkbox,
  Merge,
  Attach,
  BabelRun,
  LlmTurn,
  LlmError,
  OrgTool,
  ExternalDisk,
  Other,
};

[[nodiscard]] std::string_view EditKindKey(EditKind kind) noexcept;
[[nodiscard]] EditKind ParseEditKind(std::string_view key) noexcept;

struct UndoNode {
  UndoNodeId id = kInvalidUndoNodeId;
  UndoNodeId parent_id = kInvalidUndoNodeId;
  std::vector<UndoNodeId> children;
  size_t active_branch = 0;
  int64_t timestamp_unix = 0;
  EditKind kind = EditKind::Other;
  std::string label;
  std::string content_sha256;
  size_t content_bytes = 0;
  size_t lines_added = 0;
  size_t lines_removed = 0;

  // Root & every kKeyframeInterval-th depth hold keyframe_source;
  // all non-root nodes hold patch_from_parent.
  std::optional<std::string> keyframe_source;
  util::TextPatch patch_from_parent;

  std::optional<ViewCursorState> view_state;
};

struct UndoStepResult {
  UndoNodeId node_id = kInvalidUndoNodeId;
  std::string raw_source;
  std::optional<ViewCursorState> view_state;
  size_t child_count = 0;
};

struct UndoNavigationState {
  UndoNodeId current_id = kInvalidUndoNodeId;
  // Stores active child node ID per parent node so pruning a sibling branch
  // does not shift or corrupt restored branch selection.
  std::unordered_map<UndoNodeId, UndoNodeId> active_children;
};

enum class PruneBranchResult : uint8_t {
  Ok,
  NotFound,
  ProtectedRoot,
  ProtectedActivePath,
  ProtectedSavedPath,
};

enum class UndoLoadOutcome : uint8_t {
  LoadedExact,
  LoadedSavedWithUnsavedBranch,
  LoadedWithExternalEdit,
};

class DocHistory {
 public:
  static constexpr size_t kDefaultMaxNodes = 512;
  static constexpr size_t kDefaultMaxBytes = 32 * 1024 * 1024;
  static constexpr size_t kKeyframeInterval = 16;

  explicit DocHistory(size_t max_nodes = kDefaultMaxNodes,
                      size_t max_bytes = kDefaultMaxBytes);

  void Reset(std::string initial_source,
             std::optional<ViewCursorState> view = std::nullopt,
             bool saved_to_disk = true,
             EditKind root_kind = EditKind::Initial,
             std::string root_label = {});

  void Clear();

  UndoNodeId CommitEdit(std::string_view before_source,
                        std::optional<ViewCursorState> before_view,
                        std::string after_source,
                        std::optional<ViewCursorState> after_view,
                        EditKind kind,
                        std::string label = {});

  [[nodiscard]] std::optional<UndoStepResult> Undo(
      std::optional<ViewCursorState> current_view = std::nullopt);
  [[nodiscard]] std::optional<UndoStepResult> Redo(
      std::optional<ViewCursorState> current_view = std::nullopt);
  [[nodiscard]] std::optional<UndoStepResult> JumpToNode(
      UndoNodeId target_id,
      std::optional<ViewCursorState> current_view = std::nullopt);
  [[nodiscard]] std::optional<UndoStepResult> SwitchSiblingBranch(
      int delta,
      std::optional<ViewCursorState> current_view = std::nullopt);

  [[nodiscard]] std::expected<std::string, std::string> ReconstructSource(
      UndoNodeId id) const;

  void MarkSaved(std::string_view disk_source);

  bool SetRegister(char key, UndoNodeId id);
  bool ClearRegister(char key);
  [[nodiscard]] std::optional<UndoNodeId> RegisterNode(char key) const;
  [[nodiscard]] std::vector<char> RegistersForNode(UndoNodeId id) const;
  [[nodiscard]] const std::map<char, UndoNodeId>& Registers() const noexcept {
    return registers_;
  }
  [[nodiscard]] static bool IsValidRegisterKey(char key) noexcept;

  [[nodiscard]] UndoNavigationState SnapshotNavigationState() const;
  bool RestoreNavigationState(const UndoNavigationState& state);

  PruneBranchResult PruneBranch(UndoNodeId target_id);

  // Accessors.
  [[nodiscard]] bool Empty() const noexcept { return nodes_.empty(); }
  [[nodiscard]] UndoNodeId RootId() const noexcept { return root_id_; }
  [[nodiscard]] UndoNodeId CurrentId() const noexcept { return current_id_; }
  [[nodiscard]] UndoNodeId SavedId() const noexcept { return saved_id_; }
  [[nodiscard]] const std::string& CurrentSource() const noexcept {
    return current_source_;
  }
  [[nodiscard]] const std::unordered_map<UndoNodeId, UndoNode>& Nodes()
      const noexcept {
    return nodes_;
  }

  // C++23 deducing-this lookup.
  template <typename Self>
  [[nodiscard]] auto* Find(this Self& self, UndoNodeId id) noexcept {
    auto it = self.nodes_.find(id);
    return it == self.nodes_.end() ? nullptr : &it->second;
  }

  [[nodiscard]] bool CanUndo() const noexcept;
  [[nodiscard]] bool CanRedo() const noexcept;
  [[nodiscard]] size_t NodeCount() const noexcept { return nodes_.size(); }
  [[nodiscard]] size_t BranchCount() const noexcept;
  [[nodiscard]] size_t DepthToRoot(UndoNodeId id) const noexcept;
  [[nodiscard]] size_t UndoCount() const noexcept;
  [[nodiscard]] size_t RedoCount() const noexcept;
  [[nodiscard]] size_t TotalStorageBytes() const noexcept;
  [[nodiscard]] bool IsAncestorOf(UndoNodeId ancestor,
                                  UndoNodeId descendant) const noexcept;

  // Embedded :ORGNESS_UNDO_TREE: drawer & XDG state persistence (doc_history_io.cpp).
  [[nodiscard]] static std::filesystem::path DefaultUndoTreeDir();
  [[nodiscard]] static std::filesystem::path UndoTreeFilePathFor(
      const std::filesystem::path& org_path,
      const std::filesystem::path& state_dir = {});

  [[nodiscard]] std::expected<std::string, std::string> SaveToCompressedBase64(
      const std::filesystem::path& org_path,
      std::optional<UndoNodeId> override_saved_id = std::nullopt) const;

  [[nodiscard]] std::expected<UndoLoadOutcome, std::string>
  LoadFromCompressedBase64(std::string_view base64_payload,
                           std::string_view current_clean_source);

  [[nodiscard]] std::expected<void, std::string> SaveToFile(
      const std::filesystem::path& history_path,
      const std::filesystem::path& org_path) const;

  [[nodiscard]] std::expected<UndoLoadOutcome, std::string> LoadFromFile(
      const std::filesystem::path& history_path,
      std::string_view current_disk_source);

 private:
  [[nodiscard]] std::expected<std::string, std::string> SerializeToJson(
      const std::filesystem::path& org_path,
      std::optional<UndoNodeId> override_saved_id = std::nullopt) const;
  [[nodiscard]] std::expected<UndoLoadOutcome, std::string> LoadFromJson(
      std::string_view json_text,
      std::string_view current_disk_source);

  static size_t NodeStorageBytes(const UndoNode& node) noexcept;
  static int64_t NowUnixSeconds() noexcept;

  size_t HopsSinceKeyframe(UndoNodeId id) const noexcept;
  std::unordered_set<UndoNodeId> CollectAncestors(UndoNodeId id) const;
  void EraseSubtreeUnchecked(UndoNodeId target_id);
  void PruneToLimits();

  size_t max_nodes_ = kDefaultMaxNodes;
  size_t max_bytes_ = kDefaultMaxBytes;
  UndoNodeId next_id_ = 1;
  UndoNodeId root_id_ = kInvalidUndoNodeId;
  UndoNodeId current_id_ = kInvalidUndoNodeId;
  UndoNodeId saved_id_ = kInvalidUndoNodeId;
  std::string current_source_;
  std::unordered_map<UndoNodeId, UndoNode> nodes_;
  std::map<char, UndoNodeId> registers_;
};

// Preamble Org-drawer codec for embedding compressed undo-tree history directly
// inside the .org file header (:ORGNESS_UNDO_TREE: ... :END:).
struct ExtractedUndoDrawer {
  std::string clean_source;
  std::string base64_payload;
  bool found = false;
};

[[nodiscard]] ExtractedUndoDrawer ExtractUndoTreeDrawer(
    std::string_view raw_content);
[[nodiscard]] std::string EmbedUndoTreeDrawer(std::string_view clean_source,
                                              std::string_view base64_payload);

}  // namespace orgness::org
