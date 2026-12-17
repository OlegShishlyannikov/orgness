#include "org/doc_history.hpp"

#include "util/checkpoints.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <ranges>
#include <utility>

namespace orgness::org {

std::string_view EditKindKey(EditKind kind) noexcept {
  switch (kind) {
    case EditKind::Initial:
      return "initial";
    case EditKind::InlineEdit:
      return "inline_edit";
    case EditKind::ExternalEditor:
      return "external_editor";
    case EditKind::DeleteSubtree:
      return "delete_subtree";
    case EditKind::MoveSubtree:
      return "move_subtree";
    case EditKind::PromoteDemote:
      return "promote_demote";
    case EditKind::TodoCycle:
      return "todo_cycle";
    case EditKind::TagToggle:
      return "tag_toggle";
    case EditKind::ScheduleEdit:
      return "schedule_edit";
    case EditKind::PropertyEdit:
      return "property_edit";
    case EditKind::Rename:
      return "rename";
    case EditKind::Checkbox:
      return "checkbox";
    case EditKind::Merge:
      return "merge";
    case EditKind::Attach:
      return "attach";
    case EditKind::BabelRun:
      return "babel_run";
    case EditKind::LlmTurn:
      return "llm_turn";
    case EditKind::LlmError:
      return "llm_error";
    case EditKind::OrgTool:
      return "org_tool";
    case EditKind::ExternalDisk:
      return "external_disk";
    case EditKind::Other:
      return "other";
  }
  return "other";
}

EditKind ParseEditKind(std::string_view key) noexcept {
  if (key == "initial") return EditKind::Initial;
  if (key == "inline_edit") return EditKind::InlineEdit;
  if (key == "external_editor") return EditKind::ExternalEditor;
  if (key == "delete_subtree") return EditKind::DeleteSubtree;
  if (key == "move_subtree") return EditKind::MoveSubtree;
  if (key == "promote_demote") return EditKind::PromoteDemote;
  if (key == "todo_cycle") return EditKind::TodoCycle;
  if (key == "tag_toggle") return EditKind::TagToggle;
  if (key == "schedule_edit") return EditKind::ScheduleEdit;
  if (key == "property_edit") return EditKind::PropertyEdit;
  if (key == "rename") return EditKind::Rename;
  if (key == "checkbox") return EditKind::Checkbox;
  if (key == "merge") return EditKind::Merge;
  if (key == "attach") return EditKind::Attach;
  if (key == "babel_run") return EditKind::BabelRun;
  if (key == "llm_turn") return EditKind::LlmTurn;
  if (key == "llm_error") return EditKind::LlmError;
  if (key == "org_tool") return EditKind::OrgTool;
  if (key == "external_disk") return EditKind::ExternalDisk;
  return EditKind::Other;
}

DocHistory::DocHistory(size_t max_nodes, size_t max_bytes)
    : max_nodes_(std::max<size_t>(2, max_nodes)),
      max_bytes_(std::max<size_t>(4096, max_bytes)) {}

int64_t DocHistory::NowUnixSeconds() noexcept {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

size_t DocHistory::NodeStorageBytes(const UndoNode& node) noexcept {
  size_t total = sizeof(UndoNode) + node.label.size() + node.content_sha256.size() +
                 node.patch_from_parent.ByteSize();
  if (node.keyframe_source.has_value()) {
    total += node.keyframe_source->size();
  }
  return total;
}

void DocHistory::Clear() {
  nodes_.clear();
  registers_.clear();
  next_id_ = 1;
  root_id_ = kInvalidUndoNodeId;
  current_id_ = kInvalidUndoNodeId;
  saved_id_ = kInvalidUndoNodeId;
  current_source_.clear();
}

void DocHistory::Reset(std::string initial_source,
                       std::optional<ViewCursorState> view,
                       bool saved_to_disk,
                       EditKind root_kind,
                       std::string root_label) {
  Clear();
  UndoNode root;
  root.id = next_id_++;
  root.parent_id = kInvalidUndoNodeId;
  root.timestamp_unix = NowUnixSeconds();
  root.kind = root_kind;
  root.label = std::move(root_label);
  root.content_sha256 = util::Sha256Hex(initial_source);
  root.content_bytes = initial_source.size();
  root.keyframe_source = initial_source;
  root.view_state = std::move(view);

  root_id_ = root.id;
  current_id_ = root.id;
  saved_id_ = saved_to_disk ? root.id : kInvalidUndoNodeId;
  current_source_ = std::move(initial_source);
  nodes_.emplace(root.id, std::move(root));
}

size_t DocHistory::HopsSinceKeyframe(UndoNodeId id) const noexcept {
  size_t hops = 0;
  UndoNodeId cur = id;
  while (cur != kInvalidUndoNodeId && hops <= nodes_.size()) {
    const UndoNode* n = Find(cur);
    if (!n) {
      break;
    }
    if (n->keyframe_source.has_value()) {
      return hops;
    }
    cur = n->parent_id;
    ++hops;
  }
  return hops;
}

UndoNodeId DocHistory::CommitEdit(std::string_view before_source,
                                  std::optional<ViewCursorState> before_view,
                                  std::string after_source,
                                  std::optional<ViewCursorState> after_view,
                                  EditKind kind,
                                  std::string label) {
  if (before_source == after_source) {
    if (Empty()) {
      Reset(std::move(after_source), std::move(after_view),
            /*saved_to_disk=*/false);
    }
    return current_id_;
  }
  if (Empty()) {
    Reset(std::string(before_source), before_view, /*saved_to_disk=*/false);
  } else if (current_source_ != before_source) {
    // Re-sync the tree if an unrecorded mutation drifted current_source_.
    const std::string cur_copy = current_source_;
    CommitEdit(cur_copy, std::nullopt, std::string(before_source), before_view,
               EditKind::Other, "sync");
  }

  if (UndoNode* cur = Find(current_id_); cur && before_view.has_value()) {
    cur->view_state = std::move(before_view);
  }

  util::TextPatch patch = util::ComputeTextPatch(before_source, after_source);
  const size_t parent_hops = HopsSinceKeyframe(current_id_);

  UndoNode child;
  child.id = next_id_++;
  child.parent_id = current_id_;
  child.timestamp_unix = NowUnixSeconds();
  child.kind = kind;
  child.label = std::move(label);
  child.content_sha256 = util::Sha256Hex(after_source);
  child.content_bytes = after_source.size();
  child.lines_added = patch.added_lines;
  child.lines_removed = patch.removed_lines;
  child.patch_from_parent = std::move(patch);
  if (parent_hops + 1 >= kKeyframeInterval) {
    child.keyframe_source = after_source;
  }
  child.view_state = std::move(after_view);

  const UndoNodeId new_id = child.id;
  if (UndoNode* parent = Find(current_id_)) {
    parent->children.push_back(new_id);
    parent->active_branch = parent->children.size() - 1;
  }
  nodes_.emplace(new_id, std::move(child));
  current_id_ = new_id;
  current_source_ = std::move(after_source);

  PruneToLimits();
  return new_id;
}

std::optional<UndoStepResult> DocHistory::Undo(
    std::optional<ViewCursorState> current_view) {
  UndoNode* cur = Find(current_id_);
  if (!cur || cur->parent_id == kInvalidUndoNodeId) {
    return std::nullopt;
  }
  if (current_view.has_value()) {
    cur->view_state = std::move(current_view);
  }
  const UndoNodeId old_id = cur->id;
  const UndoNodeId parent_id = cur->parent_id;
  UndoNode* parent = Find(parent_id);
  if (!parent) {
    return std::nullopt;
  }

  std::string parent_src;
  if (auto stepped = util::ApplyPatchBackward(current_source_,
                                              cur->patch_from_parent)) {
    parent_src = std::move(*stepped);
  } else if (auto rebuilt = ReconstructSource(parent_id)) {
    parent_src = std::move(*rebuilt);
  } else {
    return std::nullopt;
  }

  if (const auto it = std::ranges::find(parent->children, old_id);
      it != parent->children.end()) {
    parent->active_branch =
        static_cast<size_t>(it - parent->children.begin());
  }
  current_id_ = parent_id;
  current_source_ = std::move(parent_src);
  return UndoStepResult{
      .node_id = parent_id,
      .raw_source = current_source_,
      .view_state = parent->view_state,
      .child_count = parent->children.size(),
  };
}

std::optional<UndoStepResult> DocHistory::Redo(
    std::optional<ViewCursorState> current_view) {
  UndoNode* cur = Find(current_id_);
  if (!cur || cur->children.empty()) {
    return std::nullopt;
  }
  if (current_view.has_value()) {
    cur->view_state = std::move(current_view);
  }
  const size_t idx = std::min(cur->active_branch, cur->children.size() - 1);
  cur->active_branch = idx;
  const UndoNodeId child_id = cur->children[idx];
  UndoNode* child = Find(child_id);
  if (!child) {
    return std::nullopt;
  }

  std::string child_src;
  if (auto stepped = util::ApplyPatchForward(current_source_,
                                             child->patch_from_parent)) {
    child_src = std::move(*stepped);
  } else if (auto rebuilt = ReconstructSource(child_id)) {
    child_src = std::move(*rebuilt);
  } else {
    return std::nullopt;
  }

  current_id_ = child_id;
  current_source_ = std::move(child_src);
  return UndoStepResult{
      .node_id = child_id,
      .raw_source = current_source_,
      .view_state = child->view_state,
      .child_count = child->children.size(),
  };
}

std::optional<UndoStepResult> DocHistory::JumpToNode(
    UndoNodeId target_id,
    std::optional<ViewCursorState> current_view) {
  UndoNode* target = Find(target_id);
  if (!target) {
    return std::nullopt;
  }
  if (current_view.has_value()) {
    if (UndoNode* cur = Find(current_id_)) {
      cur->view_state = std::move(current_view);
    }
  }
  auto rebuilt = ReconstructSource(target_id);
  if (!rebuilt) {
    return std::nullopt;
  }

  // Update active_branch pointers along root -> target_id so subsequent Undo/Redo
  // remembers this path.
  UndoNodeId walk = target_id;
  size_t guard = 0;
  while (walk != kInvalidUndoNodeId && guard++ <= nodes_.size()) {
    const UndoNode* n = Find(walk);
    if (!n || n->parent_id == kInvalidUndoNodeId) {
      break;
    }
    if (UndoNode* p = Find(n->parent_id)) {
      if (const auto it = std::ranges::find(p->children, walk);
          it != p->children.end()) {
        p->active_branch = static_cast<size_t>(it - p->children.begin());
      }
    }
    walk = n->parent_id;
  }

  current_id_ = target_id;
  current_source_ = std::move(*rebuilt);
  return UndoStepResult{
      .node_id = target_id,
      .raw_source = current_source_,
      .view_state = target->view_state,
      .child_count = target->children.size(),
  };
}

std::optional<UndoStepResult> DocHistory::SwitchSiblingBranch(
    int delta,
    std::optional<ViewCursorState> current_view) {
  if (delta == 0) {
    return std::nullopt;
  }
  UndoNode* cur = Find(current_id_);
  if (!cur) {
    return std::nullopt;
  }
  const int step = (delta > 0) ? 1 : -1;

  // Case 1: standing directly on a fork — switch active outgoing branch if in
  // range, highlighting the newly selected branch rail before stepping down.
  if (cur->children.size() > 1) {
    const ptrdiff_t next =
        static_cast<ptrdiff_t>(cur->active_branch) + step;
    if (next >= 0 && next < static_cast<ptrdiff_t>(cur->children.size())) {
      cur->active_branch = static_cast<size_t>(next);
      return UndoStepResult{
          .node_id = cur->id,
          .raw_source = current_source_,
          .view_state = cur->view_state,
          .child_count = cur->children.size(),
      };
    }
  }

  // Case 2: inside a branch — walk up to the nearest fork ancestor that has a
  // sibling in the requested direction, switch its branch, and descend to
  // matching relative depth (clamped to leaf).
  size_t rel_depth = 0;
  UndoNodeId child_id = cur->id;
  UndoNodeId anc_id = cur->parent_id;
  size_t guard = 0;
  while (anc_id != kInvalidUndoNodeId && guard++ <= nodes_.size()) {
    ++rel_depth;
    UndoNode* anc = Find(anc_id);
    if (!anc) {
      break;
    }
    if (anc->children.size() > 1) {
      const auto it = std::ranges::find(anc->children, child_id);
      const size_t cur_idx =
          (it == anc->children.end())
              ? anc->active_branch
              : static_cast<size_t>(it - anc->children.begin());
      const ptrdiff_t next_idx = static_cast<ptrdiff_t>(cur_idx) + step;
      if (next_idx >= 0 &&
          next_idx < static_cast<ptrdiff_t>(anc->children.size())) {
        anc->active_branch = static_cast<size_t>(next_idx);
        UndoNodeId target = anc->children[anc->active_branch];
        for (size_t d = 1; d < rel_depth; ++d) {
          const UndoNode* tn = Find(target);
          if (!tn || tn->children.empty()) {
            break;
          }
          const size_t b = std::min(tn->active_branch, tn->children.size() - 1);
          target = tn->children[b];
        }
        return JumpToNode(target, std::move(current_view));
      }
    }
    child_id = anc_id;
    anc_id = anc->parent_id;
  }
  return std::nullopt;
}

std::expected<std::string, std::string> DocHistory::ReconstructSource(
    UndoNodeId id) const {
  const UndoNode* target = Find(id);
  if (!target) {
    return std::unexpected("undo node not found");
  }
  if (id == current_id_) {
    return current_source_;
  }
  if (target->keyframe_source.has_value()) {
    return *target->keyframe_source;
  }

  std::vector<const UndoNode*> chain;
  const UndoNode* walk = target;
  size_t guard = 0;
  while (walk && !walk->keyframe_source.has_value() &&
         guard++ <= nodes_.size()) {
    chain.push_back(walk);
    if (walk->parent_id == kInvalidUndoNodeId) {
      return std::unexpected("undo node ancestor missing keyframe");
    }
    walk = Find(walk->parent_id);
  }
  if (!walk || !walk->keyframe_source.has_value()) {
    return std::unexpected("corrupt undo ancestor chain");
  }

  std::string text = *walk->keyframe_source;
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    auto next = util::ApplyPatchForward(text, (*it)->patch_from_parent);
    if (!next) {
      return std::unexpected(next.error());
    }
    text = std::move(*next);
  }
  return text;
}

void DocHistory::MarkSaved(std::string_view disk_source) {
  const UndoNode* cur = Find(current_id_);
  if (!cur) {
    return;
  }
  if (current_source_ == disk_source ||
      util::Sha256Hex(disk_source) == cur->content_sha256) {
    saved_id_ = current_id_;
  }
}

bool DocHistory::IsValidRegisterKey(char key) noexcept {
  return (key >= '0' && key <= '9') || (key >= 'a' && key <= 'z') ||
         (key >= 'A' && key <= 'Z');
}

bool DocHistory::SetRegister(char key, UndoNodeId id) {
  if (!IsValidRegisterKey(key) || !Find(id)) {
    return false;
  }
  registers_[key] = id;
  return true;
}

bool DocHistory::ClearRegister(char key) {
  return registers_.erase(key) > 0;
}

std::optional<UndoNodeId> DocHistory::RegisterNode(char key) const {
  const auto it = registers_.find(key);
  if (it == registers_.end() || !Find(it->second)) {
    return std::nullopt;
  }
  return it->second;
}

std::vector<char> DocHistory::RegistersForNode(UndoNodeId id) const {
  std::vector<char> out;
  for (const auto& [k, nid] : registers_) {
    if (nid == id) {
      out.push_back(k);
    }
  }
  return out;
}

UndoNavigationState DocHistory::SnapshotNavigationState() const {
  UndoNavigationState st;
  st.current_id = current_id_;
  st.active_children.reserve(nodes_.size());
  for (const auto& [id, n] : nodes_) {
    if (!n.children.empty()) {
      const size_t idx = std::min(n.active_branch, n.children.size() - 1);
      st.active_children.emplace(id, n.children[idx]);
    }
  }
  return st;
}

bool DocHistory::RestoreNavigationState(const UndoNavigationState& state) {
  if (!Find(state.current_id)) {
    return false;
  }
  auto rebuilt = ReconstructSource(state.current_id);
  if (!rebuilt) {
    return false;
  }
  for (const auto& [id, child_id] : state.active_children) {
    if (UndoNode* n = Find(id); n && !n->children.empty()) {
      const auto it = std::ranges::find(n->children, child_id);
      if (it != n->children.end()) {
        n->active_branch = static_cast<size_t>(it - n->children.begin());
      } else if (n->active_branch >= n->children.size()) {
        n->active_branch = n->children.size() - 1;
      }
    }
  }
  current_id_ = state.current_id;
  current_source_ = std::move(*rebuilt);
  return true;
}

bool DocHistory::IsAncestorOf(UndoNodeId ancestor,
                              UndoNodeId descendant) const noexcept {
  if (ancestor == kInvalidUndoNodeId || descendant == kInvalidUndoNodeId) {
    return false;
  }
  UndoNodeId walk = descendant;
  size_t guard = 0;
  while (walk != kInvalidUndoNodeId && guard++ <= nodes_.size()) {
    if (walk == ancestor) {
      return true;
    }
    const UndoNode* n = Find(walk);
    if (!n) {
      break;
    }
    walk = n->parent_id;
  }
  return false;
}

std::unordered_set<UndoNodeId> DocHistory::CollectAncestors(
    UndoNodeId id) const {
  std::unordered_set<UndoNodeId> set;
  UndoNodeId walk = id;
  size_t guard = 0;
  while (walk != kInvalidUndoNodeId && guard++ <= nodes_.size()) {
    if (!set.insert(walk).second) {
      break;
    }
    const UndoNode* n = Find(walk);
    if (!n) {
      break;
    }
    walk = n->parent_id;
  }
  return set;
}

void DocHistory::EraseSubtreeUnchecked(UndoNodeId target_id) {
  UndoNode* target = Find(target_id);
  if (!target) {
    return;
  }
  const UndoNodeId parent_id = target->parent_id;

  std::unordered_set<UndoNodeId> removed;
  auto collect = [&](this auto&& self, UndoNodeId id) -> void {
    if (!removed.insert(id).second) {
      return;
    }
    if (const UndoNode* n = Find(id)) {
      for (UndoNodeId cid : n->children) {
        self(cid);
      }
    }
  };
  collect(target_id);

  if (UndoNode* parent = Find(parent_id)) {
    const auto it = std::ranges::find(parent->children, target_id);
    if (it != parent->children.end()) {
      const size_t idx =
          static_cast<size_t>(it - parent->children.begin());
      parent->children.erase(it);
      if (parent->children.empty()) {
        parent->active_branch = 0;
      } else if (parent->active_branch > idx ||
                 parent->active_branch >= parent->children.size()) {
        parent->active_branch =
            std::min(parent->active_branch > 0 ? parent->active_branch - 1 : 0,
                     parent->children.size() - 1);
      }
    }
  }

  for (UndoNodeId id : removed) {
    nodes_.erase(id);
  }
  for (auto it = registers_.begin(); it != registers_.end();) {
    if (removed.contains(it->second)) {
      it = registers_.erase(it);
    } else {
      ++it;
    }
  }
}

PruneBranchResult DocHistory::PruneBranch(UndoNodeId target_id) {
  if (!Find(target_id)) {
    return PruneBranchResult::NotFound;
  }
  if (target_id == root_id_) {
    return PruneBranchResult::ProtectedRoot;
  }
  if (IsAncestorOf(target_id, current_id_)) {
    return PruneBranchResult::ProtectedActivePath;
  }
  if (saved_id_ != kInvalidUndoNodeId && IsAncestorOf(target_id, saved_id_)) {
    return PruneBranchResult::ProtectedSavedPath;
  }
  EraseSubtreeUnchecked(target_id);
  return PruneBranchResult::Ok;
}

void DocHistory::PruneToLimits() {
  auto over_limits = [&]() {
    return nodes_.size() > max_nodes_ ||
           (nodes_.size() > 1 && TotalStorageBytes() > max_bytes_);
  };
  if (!over_limits()) {
    return;
  }

  auto build_protected = [&]() {
    std::unordered_set<UndoNodeId> prot = CollectAncestors(current_id_);
    if (saved_id_ != kInvalidUndoNodeId) {
      for (UndoNodeId id : CollectAncestors(saved_id_)) {
        prot.insert(id);
      }
    }
    for (const auto& [k, rid] : registers_) {
      (void)k;
      for (UndoNodeId id : CollectAncestors(rid)) {
        prot.insert(id);
      }
    }
    prot.insert(root_id_);
    return prot;
  };

  // Phase 1: repeatedly drop the oldest unprotected leaf.
  while (over_limits()) {
    const auto prot = build_protected();
    UndoNodeId victim = kInvalidUndoNodeId;
    int64_t oldest_ts = std::numeric_limits<int64_t>::max();
    for (const auto& [id, n] : nodes_) {
      if (!n.children.empty() || prot.contains(id)) {
        continue;
      }
      if (n.timestamp_unix < oldest_ts ||
          (n.timestamp_unix == oldest_ts && id < victim)) {
        oldest_ts = n.timestamp_unix;
        victim = id;
      }
    }
    if (victim == kInvalidUndoNodeId) {
      break;
    }
    EraseSubtreeUnchecked(victim);
  }

  // Phase 2: if a single linear protected prefix still exceeds limits, compact
  // from the root forward by materializing a keyframe on the sole root child.
  while (over_limits()) {
    UndoNode* root = Find(root_id_);
    if (!root || root->children.size() != 1) {
      break;
    }
    const bool root_pinned =
        (root_id_ == current_id_) || (root_id_ == saved_id_) ||
        std::ranges::any_of(registers_, [&](const auto& kv) {
          return kv.second == root_id_;
        });
    if (root_pinned) {
      break;
    }
    const UndoNodeId next_root_id = root->children.front();
    UndoNode* next_root = Find(next_root_id);
    if (!next_root) {
      break;
    }
    if (!next_root->keyframe_source.has_value()) {
      auto rebuilt = ReconstructSource(next_root_id);
      if (!rebuilt) {
        break;
      }
      next_root->keyframe_source = std::move(*rebuilt);
    }
    next_root->parent_id = kInvalidUndoNodeId;
    next_root->patch_from_parent = {};
    const UndoNodeId old_root = root_id_;
    root_id_ = next_root_id;
    nodes_.erase(old_root);
  }

  // Phase 3: hard cap fallback when saved_id_, registers, or a pinned root
  // prevented Phases 1-2 from bringing nodes_/bytes under limits. Preserve
  // ONLY current_id_ and its ancestor chain, dropping oldest non-current leaves
  // first and then compacting the root toward current_id_.
  if (over_limits()) {
    const auto cur_ancestors = CollectAncestors(current_id_);
    while (over_limits()) {
      UndoNodeId victim = kInvalidUndoNodeId;
      int64_t oldest_ts = std::numeric_limits<int64_t>::max();
      for (const auto& [id, n] : nodes_) {
        if (!n.children.empty() || cur_ancestors.contains(id)) {
          continue;
        }
        if (n.timestamp_unix < oldest_ts ||
            (n.timestamp_unix == oldest_ts && id < victim)) {
          oldest_ts = n.timestamp_unix;
          victim = id;
        }
      }
      if (victim == kInvalidUndoNodeId) {
        break;
      }
      if (victim == saved_id_) {
        saved_id_ = kInvalidUndoNodeId;
      }
      EraseSubtreeUnchecked(victim);
    }
    while (over_limits() && root_id_ != current_id_) {
      UndoNode* root = Find(root_id_);
      if (!root || root->children.size() != 1) {
        break;
      }
      const UndoNodeId next_root_id = root->children.front();
      UndoNode* next_root = Find(next_root_id);
      if (!next_root) {
        break;
      }
      if (!next_root->keyframe_source.has_value()) {
        auto rebuilt = ReconstructSource(next_root_id);
        if (!rebuilt) {
          break;
        }
        next_root->keyframe_source = std::move(*rebuilt);
      }
      next_root->parent_id = kInvalidUndoNodeId;
      next_root->patch_from_parent = {};
      const UndoNodeId old_root = root_id_;
      root_id_ = next_root_id;
      if (saved_id_ == old_root) {
        saved_id_ = kInvalidUndoNodeId;
      }
      for (auto it = registers_.begin(); it != registers_.end();) {
        if (it->second == old_root) {
          it = registers_.erase(it);
        } else {
          ++it;
        }
      }
      nodes_.erase(old_root);
    }
  }
}

bool DocHistory::CanUndo() const noexcept {
  const UndoNode* cur = Find(current_id_);
  return cur && cur->parent_id != kInvalidUndoNodeId;
}

bool DocHistory::CanRedo() const noexcept {
  const UndoNode* cur = Find(current_id_);
  return cur && !cur->children.empty();
}

size_t DocHistory::BranchCount() const noexcept {
  if (nodes_.empty()) {
    return 0;
  }
  size_t leaves = 0;
  for (const auto& [id, n] : nodes_) {
    (void)id;
    if (n.children.empty()) {
      ++leaves;
    }
  }
  return std::max<size_t>(1, leaves);
}

size_t DocHistory::DepthToRoot(UndoNodeId id) const noexcept {
  size_t depth = 0;
  UndoNodeId walk = id;
  while (walk != kInvalidUndoNodeId && depth <= nodes_.size()) {
    const UndoNode* n = Find(walk);
    if (!n || n->parent_id == kInvalidUndoNodeId) {
      break;
    }
    walk = n->parent_id;
    ++depth;
  }
  return depth;
}

size_t DocHistory::UndoCount() const noexcept {
  return DepthToRoot(current_id_);
}

size_t DocHistory::RedoCount() const noexcept {
  size_t depth = 0;
  UndoNodeId walk = current_id_;
  while (walk != kInvalidUndoNodeId && depth <= nodes_.size()) {
    const UndoNode* n = Find(walk);
    if (!n || n->children.empty()) {
      break;
    }
    const size_t idx = std::min(n->active_branch, n->children.size() - 1);
    walk = n->children[idx];
    ++depth;
  }
  return depth;
}

size_t DocHistory::TotalStorageBytes() const noexcept {
  size_t total = 0;
  for (const auto& [id, n] : nodes_) {
    (void)id;
    total += NodeStorageBytes(n);
  }
  return total;
}

}  // namespace orgness::org
