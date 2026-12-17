#pragma once

#include "org/escape.hpp"
#include "org/dialogue.hpp"
#include <concepts>
#include <filesystem>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace orgness::org {

struct TransparentStringHash {
  using is_transparent = void;
  size_t operator()(std::string_view sv) const noexcept {
    return std::hash<std::string_view>{}(sv);
  }
  size_t operator()(const std::string& s) const noexcept {
    return std::hash<std::string_view>{}(s);
  }
  size_t operator()(const char* s) const noexcept {
    return std::hash<std::string_view>{}(s);
  }
};

using NodeMap = std::unordered_map<std::string,
                                   struct OrgNode,
                                   TransparentStringHash,
                                   std::equal_to<>>;

enum class NodeKind {
  System,
  User,
  Assistant,
  Step,
  Tool,
  Merge,
  Summary,
  Raw,
};

enum class NodeStatus {
  None,
  Running,
  AwaitingApproval,
  Done,
  Cancelled,
  Error,
};

struct OrgNode {
  std::string id;
  int level = 1;
  NodeKind kind = NodeKind::Raw;
  std::string title;
  std::vector<std::string> tags;
  std::vector<std::pair<std::string, std::string>> properties;
  std::vector<std::string> extra_drawers;
  std::string thinking;
  std::string body;
  std::string tool_args_json;
  std::string tool_result_lang;
  bool tool_result_truncated = false;
  bool collapsed = false;
  NodeStatus status = NodeStatus::None;
  std::string parent_id;
  std::vector<std::string> children;
  size_t own_start_byte = 0;
  size_t own_end_byte = 0;
};

struct OrgDocument {
  std::string raw_source;
  // Optional read-only :ORGNESS_UNDO_TREE: preamble drawer extracted on load
  // (kept out of raw_source so DocHistory, OrgViewModel, and LLM context never
  // recurse on or expose the compressed history blob).
  std::string embedded_undo_tree_blob;
  std::string raw_disk_source;
  std::vector<std::string> preamble_lines;
  std::vector<std::pair<std::string, std::string>> file_keywords;
  std::vector<std::string> root_ids;
  NodeMap nodes;

  // C++23 deducing-this + transparent string lookup (lvalue-only so temporaries cannot dangle).
  template <typename Self>
  [[nodiscard]] auto* Find(this Self& self, std::string_view id) noexcept {
    auto it = self.nodes.find(id);
    return it == self.nodes.end() ? nullptr : &it->second;
  }

  std::optional<std::string_view> GetFileKeyword(std::string_view key) const;
  std::string_view NodeRawSlice(const OrgNode& node) const;
  bool HasAnyMergeEdges() const;
};

// Cycle-safe document-order pre-order traversal using a C++23 recursive lambda.
// Visitor receives `const OrgNode&`; if it returns `bool`, returning false
// stops traversal early.
template <typename Fn>
void TraversePreOrder(const OrgDocument& doc, Fn&& visitor) {
  std::unordered_set<std::string_view> visited;
  visited.reserve(doc.nodes.size());
  bool keep_going = true;

  auto dfs = [&](this auto&& self, std::string_view id) -> void {
    if (!keep_going) {
      return;
    }
    const OrgNode* node = doc.Find(id);
    if (!node || !visited.insert(node->id).second) {
      return;
    }
    if constexpr (std::convertible_to<
                      std::invoke_result_t<Fn&, const OrgNode&>, bool>) {
      if (!visitor(*node)) {
        keep_going = false;
        return;
      }
    } else {
      visitor(*node);
    }
    for (const auto& cid : node->children) {
      if (!keep_going) {
        return;
      }
      self(cid);
    }
  };

  for (const auto& rid : doc.root_ids) {
    if (!keep_going) {
      break;
    }
    dfs(rid);
  }
}

std::string_view NodeKindLabel(NodeKind kind);
bool IsNodeEditable(NodeKind kind);
bool IsNodeReadOnly(const OrgDocument& doc, std::string_view id);
NodeStatus ParseNodeStatus(std::string_view value);
std::string_view NodeStatusLabel(NodeStatus status);

struct ToolNodeRecord {
  std::string tool_call_id;
  std::string tool_name;
  std::string summary;
  std::string args_json;
  std::string output;
  std::string artifact_rel_path;
  bool is_error = false;
  bool truncated = false;
  std::string result_lang;  // Empty -> #+begin_example; e.g. "diff" -> #+begin_src diff.
  bool collapsed = false;
  bool persist_node = false;
  std::string checkpoint_id = {};
};

std::optional<std::string_view> GetProperty(const OrgNode& node,
                                            std::string_view key);
bool HasTag(const OrgNode& node, std::string_view tag);

struct TodoKeywordConfig {
  std::vector<std::string> active;
  std::vector<std::string> done;
  std::vector<std::string> sequence;  // active + done in declared order.
};

TodoKeywordConfig ParseTodoConfig(const OrgDocument& doc);

std::string GenerateNodeId(const OrgDocument& doc);
void RebuildRawSource(OrgDocument& doc);
bool EnsurePersistentId(OrgDocument& doc,
                        std::string_view id,
                        std::string& out_id);
std::string AddChildNode(
    OrgDocument& doc,
    std::string_view parent_id,
    NodeKind kind,
    std::string_view title,
    std::string_view body = {},
    const std::vector<std::pair<std::string, std::string>>& extra_props = {});
std::string AddSiblingNode(
    OrgDocument& doc,
    std::string_view sibling_id,
    NodeKind kind,
    std::string_view title,
    std::string_view body = {},
    const std::vector<std::pair<std::string, std::string>>& extra_props = {});
std::string AddMergeNode(OrgDocument& doc,
                         const std::vector<std::string>& source_ids,
                         std::string_view title);
bool RenameNode(OrgDocument& doc,
                std::string_view id,
                std::string_view new_title);
bool CycleNodeTodoKeyword(OrgDocument& doc,
                          std::string_view id,
                          std::string* out_new_keyword = nullptr);
bool SetNodeTodoKeyword(OrgDocument& doc,
                        std::string_view id,
                        std::string_view keyword);
bool ToggleNodeTag(OrgDocument& doc, std::string_view id, std::string_view tag);
bool UpsertNodeProperties(
    OrgDocument& doc,
    std::string_view id,
    const std::vector<std::pair<std::string, std::string>>& updates);
bool RemoveNodeProperty(OrgDocument& doc,
                        std::string_view id,
                        std::string_view key);
bool UpdateAssistantNodeInPlace(
    OrgDocument& doc,
    std::string_view id,
    std::string_view title,
    std::string_view thinking,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& prop_updates,
    size_t& out_old_slice_len,
    std::string& out_formatted,
    std::ptrdiff_t& out_delta);
// Parses any deeper Org subheadings embedded in `id`'s raw slice into real
// child OrgNodes (inserted before existing children such as tool groups) so
// live-streamed LLM replies match ParseOrg() structure without reopening disk.
bool MaterializeNodeSubheadings(OrgDocument& doc, std::string_view id);
std::string AddStepNode(OrgDocument& doc,
                        std::string_view assistant_id,
                        int step_number,
                        std::string_view thinking,
                        std::string_view text);
bool IsToolGroupNode(const OrgNode& node);
std::string EnsureToolGroupNode(OrgDocument& doc,
                                std::string_view assistant_id,
                                bool* created_out = nullptr);
std::string AddToolNode(OrgDocument& doc,
                        std::string_view assistant_id,
                        int step_number,
                        const ToolNodeRecord& rec);
bool AppendToolNodesBatch(
    OrgDocument& doc,
    std::string_view assistant_id,
    const std::vector<std::pair<int, ToolNodeRecord>>& items,
    std::string* group_id_out = nullptr,
    bool* created_group_out = nullptr,
    std::vector<std::string>* added_tool_ids_out = nullptr);
bool ParseToolNodeBlocks(const OrgNode& node, ToolNodeRecord& out);
bool MoveSubtree(OrgDocument& doc, std::string_view id, int direction);
bool PromoteSubtree(OrgDocument& doc, std::string_view id);
bool DemoteSubtree(OrgDocument& doc, std::string_view id);
bool DeleteSubtree(OrgDocument& doc, std::string_view id);
bool IsPureRawSubtree(const OrgDocument& doc, std::string_view id);
std::string EditableRegionRoot(const OrgDocument& doc,
                               std::string_view id,
                               std::string_view stop_at_root_id = {});
size_t LeadingEditableRawChildCount(const OrgDocument& doc,
                                    std::string_view root_id);
size_t SubtreeNodeCount(const OrgDocument& doc, std::string_view id);
std::string GetDocumentPreamble(const OrgDocument& doc);
void SetDocumentPreamble(OrgDocument& doc, std::string_view new_preamble);
bool UpsertFileKeyword(OrgDocument& doc,
                       std::string_view key,
                       std::string_view value);
size_t RecoverStaleRunningNodes(OrgDocument& doc);
std::string GetTrimmedCwdKeyword(const OrgDocument& doc);
std::filesystem::path ResolveSessionCwd(
    const OrgDocument& doc,
    const std::filesystem::path& session_dir,
    const std::filesystem::path& fallback_cwd);
std::string GetNodeRawBody(const OrgDocument& doc, std::string_view id);
std::string GetNodeRawSubtreeBody(const OrgDocument& doc,
                                  std::string_view root_id,
                                  size_t consumed_child_count);
bool SetNodeRawBody(OrgDocument& doc,
                    std::string_view id,
                    std::string_view new_raw_body);
bool SetNodeRawSubtreeBody(OrgDocument& doc,
                           std::string_view root_id,
                           size_t consumed_child_count,
                           std::string_view new_raw_body);
std::string AppendNodeLine(OrgDocument& doc,
                           std::string_view id,
                           std::string_view line,
                           std::string_view fallback_title = "Media");

struct AttachResult {
  std::string relative_link;  // Prefixed with "file:".
  std::string error;
};

std::filesystem::path ArtifactsDirForSession(
    const std::filesystem::path& session_path);
AttachResult AttachFileToArtifacts(const std::filesystem::path& session_path,
                                   std::string_view raw_source_path);
AttachResult WriteBytesToArtifacts(const std::filesystem::path& session_path,
                                   std::string_view prefix,
                                   std::string_view extension,
                                   std::string_view bytes);
AttachResult WriteClipboardPngToArtifacts(
    const std::filesystem::path& session_path,
    std::string_view png_bytes);

enum class SaveStatus {
  Ok,
  ExternalConflict,
  Error,
};

struct SaveResult {
  SaveStatus status = SaveStatus::Error;
  std::string error;
};

SaveResult WriteFileAtomicSimple(const std::filesystem::path& path,
                                 std::string_view content);
SaveResult SaveOrgAtomic(const std::filesystem::path& path,
                         std::string_view content,
                         const std::string& expected_disk_content,
                         bool force = false);

}  // namespace orgness::org
