#include "org/dialogue.hpp"

#include "org/document.hpp"
#include "org/sparse_filter.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <ranges>
#include <unordered_set>

namespace orgness::org {

namespace {

std::string NormalizeHeadingKey(std::string_view sv) {
  std::string collapsed;
  collapsed.reserve(sv.size());
  bool in_ws = true;
  for (char c : sv) {
    if (util::IsAsciiSpace(c)) {
      if (!in_ws) {
        collapsed.push_back(' ');
        in_ws = true;
      }
    } else {
      collapsed.push_back(c);
      in_ws = false;
    }
  }
  if (!collapsed.empty() && collapsed.back() == ' ') {
    collapsed.pop_back();
  }
  return util::FoldCaseUtf8(collapsed);
}

std::string_view RawHeadingWithoutStarsOrTags(const OrgDocument& doc,
                                              const OrgNode& node) {
  const std::string_view slice = doc.NodeRawSlice(node);
  const size_t nl = slice.find('\n');
  std::string_view line =
      (nl == std::string_view::npos) ? slice : slice.substr(0, nl);
  while (!line.empty() && line.front() == '*') {
    line.remove_prefix(1);
  }
  line = util::TrimAllWs(line);
  if (!node.tags.empty() && line.size() >= 3 && line.back() == ':') {
    size_t pos = line.size();
    while (pos > 0 && !util::IsAsciiHorizSpace(line[pos - 1])) {
      --pos;
    }
    if (line[pos] == ':') {
      line = line.substr(0, pos);
    }
  }
  return line;
}

std::string_view StrippedHeadingTitle(const OrgDocument& doc,
                                      const OrgNode& node) {
  std::string_view t = util::TrimLeftWs(node.title);
  if (const std::string_view kw = ExtractTodoKeyword(doc, node); !kw.empty()) {
    t = util::TrimLeftWs(t.substr(kw.size()));
  }
  if (t.size() >= 4 && t[0] == '[' && t[1] == '#' && util::IsAsciiAlpha(t[2]) &&
      t[3] == ']' && (t.size() == 4 || util::IsAsciiHorizSpace(t[4]))) {
    t.remove_prefix(4);
  }
  return t;
}

}  // namespace

std::string FindHeadingByLinkTarget(const OrgDocument& doc,
                                    std::string_view heading_query) {
  while (!heading_query.empty() && heading_query.front() == '*') {
    heading_query.remove_prefix(1);
  }
  const std::string want = NormalizeHeadingKey(heading_query);
  if (want.empty()) {
    return {};
  }
  std::vector<const OrgNode*> order;
  order.reserve(doc.nodes.size());
  TraversePreOrder(doc, [&](const OrgNode& node) { order.push_back(&node); });

  if (auto it = std::ranges::find_if(order, [&](const OrgNode* node) {
        return NormalizeHeadingKey(RawHeadingWithoutStarsOrTags(doc, *node)) ==
               want;
      });
      it != order.end()) {
    return (*it)->id;
  }
  if (auto it = std::ranges::find_if(order, [&](const OrgNode* node) {
        return NormalizeHeadingKey(StrippedHeadingTitle(doc, *node)) == want;
      });
      it != order.end()) {
    return (*it)->id;
  }
  return {};
}

std::vector<std::string> GetMergeParents(const OrgNode& node) {
  const auto prop = GetProperty(node, "MERGE_FROM");
  if (!prop.has_value()) {
    return {};
  }
  std::vector<std::string> out;
  size_t i = 0;
  const std::string_view sv = *prop;
  while (i < sv.size()) {
    while (i < sv.size() && util::IsAsciiSpace(sv[i])) {
      ++i;
    }
    const size_t start = i;
    while (i < sv.size() && !util::IsAsciiSpace(sv[i])) {
      ++i;
    }
    if (i > start) {
      out.emplace_back(sv.substr(start, i - start));
    }
  }
  return out;
}

bool IsDialogueNode(const OrgNode& node) {
  return node.kind == NodeKind::User || node.kind == NodeKind::Assistant ||
         node.kind == NodeKind::Merge || node.kind == NodeKind::System ||
         node.kind == NodeKind::Summary;
}

bool StartsNewThread(const OrgNode& node) {
  const auto prop = GetProperty(node, "THREAD");
  return prop.has_value() &&
         util::EqualsIgnoreCaseAscii(util::TrimWs(*prop), "new");
}

bool HasDialogueChild(const OrgDocument& doc, std::string_view parent_id) {
  const OrgNode* parent = doc.Find(parent_id);
  if (!parent) {
    return false;
  }
  return std::ranges::any_of(parent->children, [&](std::string_view cid) {
    const OrgNode* child = doc.Find(cid);
    return child && IsDialogueNode(*child);
  });
}

bool HasFollowingDialogueSibling(const OrgDocument& doc, std::string_view id) {
  const OrgNode* node = doc.Find(id);
  if (!node || node->parent_id.empty()) {
    return false;
  }
  const OrgNode* parent = doc.Find(node->parent_id);
  if (!parent) {
    return false;
  }
  const auto it = std::ranges::find(parent->children, node->id);
  if (it == parent->children.end()) {
    return false;
  }
  for (auto next = std::next(it); next != parent->children.end(); ++next) {
    const OrgNode* sib = doc.Find(*next);
    if (!sib || !IsDialogueNode(*sib)) {
      continue;
    }
    if (StartsNewThread(*sib)) {
      return false;
    }
    return true;
  }
  return false;
}

std::string ContextParentId(const OrgDocument& doc, std::string_view id) {
  const OrgNode* node = doc.Find(id);
  if (!node || node->parent_id.empty()) {
    return {};
  }
  if (!IsDialogueNode(*node) || StartsNewThread(*node)) {
    return node->parent_id;
  }
  const OrgNode* parent = doc.Find(node->parent_id);
  if (!parent) {
    return {};
  }
  const auto it = std::ranges::find(parent->children, node->id);
  if (it == parent->children.end() || it == parent->children.begin()) {
    return node->parent_id;
  }
  size_t i = static_cast<size_t>(it - parent->children.begin());
  while (i > 0) {
    --i;
    const OrgNode* sib = doc.Find(parent->children[i]);
    if (!sib || !IsDialogueNode(*sib)) {
      continue;
    }
    const bool skip_running_assistant =
        sib->kind == NodeKind::Assistant && sib->status == NodeStatus::Running;
    const bool skip_peer_assistant =
        node->kind == NodeKind::Assistant && sib->kind == NodeKind::Assistant;
    if (skip_running_assistant || skip_peer_assistant) {
      if (StartsNewThread(*sib)) {
        return node->parent_id;
      }
      continue;
    }
    return sib->id;
  }
  return node->parent_id;
}

std::vector<std::string> BuildThreadPath(const OrgDocument& doc,
                                         std::string_view node_id) {
  const OrgNode* target = doc.Find(node_id);
  if (!target) {
    return {};
  }
  std::vector<const OrgNode*> chain;
  std::unordered_set<std::string_view> seen;
  const OrgNode* cur = target;
  while (cur && seen.insert(cur->id).second) {
    chain.push_back(cur);
    const std::string ctx_parent = ContextParentId(doc, cur->id);
    cur = ctx_parent.empty() ? nullptr : doc.Find(ctx_parent);
  }
  std::ranges::reverse(chain);

  auto is_excluded = [](const OrgNode& n) {
    return n.kind == NodeKind::Raw || HasTag(n, "noexport");
  };

  std::vector<std::string> out;
  for (size_t i = 0; i < chain.size(); ++i) {
    const OrgNode* node = chain[i];
    if (is_excluded(*node)) {
      continue;
    }
    out.push_back(node->id);
    if (node->kind == NodeKind::Assistant) {
      const OrgNode* next_in_chain =
          (i + 1 < chain.size()) ? chain[i + 1] : nullptr;
      const bool target_is_trace_child =
          next_in_chain && (next_in_chain->kind == NodeKind::Step ||
                            next_in_chain->kind == NodeKind::Tool);
      std::unordered_set<std::string_view> raw_seen;
      // C++23 recursive lambda (zero std::function heap overhead).
      auto append_raw = [&](this auto&& self, std::string_view rid) -> void {
        const OrgNode* rn = doc.Find(rid);
        if (!rn || rn->kind != NodeKind::Raw ||
            !raw_seen.insert(rn->id).second || HasTag(*rn, "noexport")) {
          return;
        }
        out.push_back(rn->id);
        for (const auto& rcid : rn->children) {
          self(rcid);
        }
      };
      for (const auto& cid : node->children) {
        const OrgNode* child = doc.Find(cid);
        if (!child || HasTag(*child, "noexport")) {
          continue;
        }
        if (child->kind == NodeKind::Raw) {
          append_raw(cid);
          continue;
        }
        if (child->kind != NodeKind::Step && child->kind != NodeKind::Tool) {
          continue;
        }
        if (target_is_trace_child && child->id == next_in_chain->id) {
          break;  // next_in_chain will be emitted on the next iteration.
        }
        out.push_back(child->id);
        if (IsToolGroupNode(*child)) {
          for (const auto& gcid : child->children) {
            const OrgNode* gc = doc.Find(gcid);
            if (gc && gc->kind == NodeKind::Tool && !HasTag(*gc, "noexport")) {
              out.push_back(gc->id);
            }
          }
        }
      }
    } else if (IsToolGroupNode(*node)) {
      const OrgNode* next_in_chain =
          (i + 1 < chain.size()) ? chain[i + 1] : nullptr;
      for (const auto& gcid : node->children) {
        const OrgNode* gc = doc.Find(gcid);
        if (!gc || gc->kind != NodeKind::Tool || HasTag(*gc, "noexport")) {
          continue;
        }
        if (next_in_chain && gc->id == next_in_chain->id) {
          break;
        }
        out.push_back(gc->id);
      }
    }
  }
  if (out.empty()) {
    out.push_back(target->id);
  }
  return out;
}

}  // namespace orgness::org
