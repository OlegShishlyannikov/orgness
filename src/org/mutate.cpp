#include "org/document.hpp"
#include "org/escape.hpp"
#include "org/internal.hpp"
#include "org/parser.hpp"
#include "org/schedule.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <atomic>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

namespace orgness::org {

namespace {

std::string ReplaceFirstLine(std::string_view slice,
                             std::string_view new_first_line) {
  const size_t nl = slice.find('\n');
  if (nl == std::string_view::npos) {
    return std::string(new_first_line);
  }
  std::string out(new_first_line);
  out.append(slice.substr(nl));
  return out;
}

std::string ShiftLeadingStars(std::string_view slice, int new_level) {
  size_t stars = 0;
  while (stars < slice.size() && slice[stars] == '*') {
    ++stars;
  }
  std::string out(static_cast<size_t>(std::max(1, new_level)), '*');
  out.append(slice.substr(stars));
  return out;
}

std::vector<std::string>* SiblingVectorFor(OrgDocument& doc,
                                           std::string_view parent_id) {
  if (parent_id.empty()) {
    return &doc.root_ids;
  }
  auto* parent = doc.Find(parent_id);
  return parent ? &parent->children : nullptr;
}

void ShiftSubtreeLevels(
    OrgDocument& doc,
    const std::string& root_id,
    int delta,
    std::unordered_map<std::string, std::string>& overrides) {
  std::unordered_set<std::string_view> visited;
  auto dfs = [&](this auto&& self, std::string_view id) -> void {
    auto* node = doc.Find(id);
    if (!node || !visited.insert(node->id).second) {
      return;
    }
    node->level = std::max(1, node->level + delta);
    overrides.emplace(node->id,
                      ShiftLeadingStars(doc.NodeRawSlice(*node), node->level));
    for (const auto& cid : node->children) {
      self(cid);
    }
  };
  dfs(root_id);
}

std::string InsertIdProperty(std::string_view slice, std::string_view new_id) {
  const size_t first_nl = slice.find('\n');
  if (first_nl == std::string_view::npos) {
    return std::string(slice) + "\n:PROPERTIES:\n:ID: " + std::string(new_id) +
           "\n:END:";
  }
  size_t after_prefix = first_nl + 1;
  if (const auto leading = FindLeadingPlanningLine(slice)) {
    if (leading->line_end_incl_nl >= slice.size()) {
      return std::string(slice.substr(0, leading->line_end_excl_nl)) +
             "\n:PROPERTIES:\n:ID: " + std::string(new_id) + "\n:END:";
    }
    after_prefix = leading->line_end_incl_nl;
  }
  const size_t line2_end = slice.find('\n', after_prefix);
  const std::string_view line2 = util::TrimAllWs(
      (line2_end == std::string_view::npos)
          ? slice.substr(after_prefix)
          : slice.substr(after_prefix, line2_end - after_prefix));
  if (util::EqualsIgnoreCaseAscii(line2, ":PROPERTIES:") &&
      line2_end != std::string_view::npos) {
    std::string out(slice.substr(0, line2_end + 1));
    out += ":ID: ";
    out.append(new_id);
    out.push_back('\n');
    out.append(slice.substr(line2_end + 1));
    return out;
  }
  std::string out(slice.substr(0, after_prefix));
  out += ":PROPERTIES:\n:ID: ";
  out.append(new_id);
  out += "\n:END:\n";
  out.append(slice.substr(after_prefix));
  return out;
}

std::string InsertNodeAt(
    OrgDocument& doc,
    std::string_view parent_id,
    size_t insert_pos,
    int level,
    NodeKind kind,
    std::string_view title,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& extra_props) {
  OrgNode node;
  node.id = GenerateNodeId(doc);
  node.level = std::max(1, level);
  node.kind = kind;
  node.title = detail::SanitizeSingleLine(title);
  node.body = std::string(body);
  node.parent_id = std::string(parent_id);
  node.properties.emplace_back("ID", node.id);
  for (const auto& kv : extra_props) {
    const std::string k = detail::SanitizeSingleLine(kv.first);
    const std::string v = detail::SanitizeSingleLine(kv.second);
    if (k.empty()) {
      continue;
    }
    node.properties.emplace_back(k, v);
    if (util::EqualsIgnoreCaseAscii(k, "STATUS")) {
      node.status = ParseNodeStatus(v);
    }
  }

  const std::string raw = detail::FormatNewNodeRaw(node, node.properties, body);
  const std::string id = node.id;
  doc.nodes.emplace(id, std::move(node));

  if (parent_id.empty()) {
    const size_t pos = std::min(insert_pos, doc.root_ids.size());
    doc.root_ids.insert(doc.root_ids.begin() + static_cast<ptrdiff_t>(pos), id);
  } else if (auto* parent = doc.Find(parent_id)) {
    parent->collapsed = false;
    const size_t pos = std::min(insert_pos, parent->children.size());
    parent->children.insert(
        parent->children.begin() + static_cast<ptrdiff_t>(pos), id);
  }

  detail::RebuildRawSourceWithOverrides(doc, {{id, raw}});
  return id;
}

void EraseSubtreeNodes(OrgDocument& doc, const std::string& root_id) {
  std::unordered_set<std::string> visited;
  auto dfs = [&](this auto&& self, const std::string& id) -> void {
    if (!visited.insert(id).second) {
      return;
    }
    auto it = doc.nodes.find(id);
    if (it == doc.nodes.end()) {
      return;
    }
    const std::vector<std::string> children = std::move(it->second.children);
    doc.nodes.erase(it);
    for (const auto& cid : children) {
      self(cid);
    }
  };
  dfs(root_id);
}

std::string RightmostDescendantId(const OrgDocument& doc,
                                  const std::string& root_id) {
  std::string cur = root_id;
  std::unordered_set<std::string> visited;
  visited.insert(cur);
  while (const auto* node = doc.Find(cur)) {
    if (node->children.empty() || !visited.insert(node->children.back()).second) {
      break;
    }
    cur = node->children.back();
  }
  return cur;
}

std::string TrimTrailingNewlines(std::string_view slice) {
  while (!slice.empty() && slice.back() == '\n') {
    slice.remove_suffix(1);
  }
  return std::string(slice);
}

bool IsValidPropKey(std::string_view key) noexcept {
  if (key.empty()) {
    return false;
  }
  return std::ranges::all_of(key, [](unsigned char c) noexcept {
    return c > 0x20 && c != ':' && c != 0x7f;
  });
}

// Rewrites `:ID: ...` inside the leading :PROPERTIES: drawer of `slice` so a
// spliced child never leaves a colliding :ID: value on disk.
std::string RewritePropertyIdInSlice(std::string_view slice,
                                     std::string_view new_id) {
  const size_t first_nl = slice.find('\n');
  if (first_nl == std::string_view::npos) {
    return std::string(slice);
  }
  size_t pos = first_nl + 1;
  if (const auto leading = FindLeadingPlanningLine(slice)) {
    if (leading->line_end_incl_nl >= slice.size()) {
      return std::string(slice);
    }
    pos = leading->line_end_incl_nl;
  }
  size_t nl = slice.find('\n', pos);
  const std::string_view props_hdr = util::TrimAllWs(
      nl == std::string_view::npos ? slice.substr(pos)
                                   : slice.substr(pos, nl - pos));
  if (!util::EqualsIgnoreCaseAscii(props_hdr, ":PROPERTIES:") ||
      nl == std::string_view::npos) {
    return std::string(slice);
  }
  pos = nl + 1;
  std::string out(slice.substr(0, pos));
  bool replaced = false;
  while (pos <= slice.size()) {
    nl = slice.find('\n', pos);
    const size_t line_end =
        (nl == std::string_view::npos) ? slice.size() : nl;
    const std::string_view line = slice.substr(pos, line_end - pos);
    const std::string_view trimmed = util::TrimAllWs(line);
    if (util::EqualsIgnoreCaseAscii(trimmed, ":END:")) {
      out.append(slice.substr(pos));
      return out;
    }
    if (!replaced && trimmed.size() >= 4 && trimmed.front() == ':') {
      const size_t close = trimmed.find(':', 1);
      if (close != std::string_view::npos &&
          util::EqualsIgnoreCaseAscii(trimmed.substr(1, close - 1), "ID")) {
        size_t indent = 0;
        while (indent < line.size() && util::IsAsciiHorizSpace(line[indent])) {
          ++indent;
        }
        out.append(line.substr(0, indent));
        out += ":ID: ";
        out.append(new_id);
        replaced = true;
      } else {
        out.append(line);
      }
    } else {
      out.append(line);
    }
    if (nl == std::string_view::npos) {
      break;
    }
    out.push_back('\n');
    pos = nl + 1;
  }
  return out;
}

void SpliceReparsedNodeChildren(OrgDocument& doc,
                                const std::string& node_id,
                                const OrgDocument& reparsed,
                                const OrgNode& rn0) {
  std::unordered_map<std::string, std::string> overrides;
  overrides.emplace(node_id, TrimTrailingNewlines(reparsed.NodeRawSlice(rn0)));

  static std::atomic<uint64_t> g_inline_synth_seq{1};
  std::unordered_set<std::string> seen_explicit_ids;
  std::vector<std::string> new_direct_children;
  if (!rn0.children.empty()) {
    std::unordered_set<std::string_view> visited;
    auto clone = [&](this auto&& self, std::string_view src_id,
                     const std::string& mapped_parent) -> std::string {
      const auto* src = reparsed.Find(src_id);
      if (!src || !visited.insert(src->id).second) {
        return {};
      }
      const auto raw_prop_id = GetProperty(*src, "ID");
      const bool has_explicit_id =
          raw_prop_id.has_value() && !raw_prop_id->empty();
      bool collided_explicit_id = false;
      std::string mapped_id = src->id;
      if (has_explicit_id) {
        const std::string prop_id_str(*raw_prop_id);
        if (doc.nodes.contains(prop_id_str) ||
            !seen_explicit_ids.insert(prop_id_str).second) {
          collided_explicit_id = true;
          mapped_id = GenerateNodeId(doc);
          seen_explicit_ids.insert(mapped_id);
        } else {
          mapped_id = prop_id_str;
        }
      } else if (mapped_id.starts_with("__line_") ||
                 doc.nodes.contains(mapped_id)) {
        do {
          mapped_id = "__node_" +
                      std::to_string(g_inline_synth_seq.fetch_add(
                          1, std::memory_order_relaxed));
        } while (doc.nodes.contains(mapped_id));
      }
      OrgNode copy = *src;
      copy.id = mapped_id;
      copy.parent_id = mapped_parent;
      copy.children.clear();
      copy.collapsed = false;
      copy.own_start_byte = 0;
      copy.own_end_byte = 0;
      std::string raw_slice = TrimTrailingNewlines(reparsed.NodeRawSlice(*src));
      if (collided_explicit_id) {
        for (auto& [k, v] : copy.properties) {
          if (util::EqualsIgnoreCaseAscii(k, "ID")) {
            v = mapped_id;
            break;
          }
        }
        raw_slice = RewritePropertyIdInSlice(raw_slice, mapped_id);
      }
      doc.nodes.emplace(mapped_id, std::move(copy));
      overrides.emplace(mapped_id, std::move(raw_slice));
      std::vector<std::string> kids;
      kids.reserve(src->children.size());
      for (const auto& cid : src->children) {
        if (std::string mk = self(cid, mapped_id); !mk.empty()) {
          kids.push_back(std::move(mk));
        }
      }
      doc.nodes[mapped_id].children = std::move(kids);
      return mapped_id;
    };
    new_direct_children.reserve(rn0.children.size());
    for (const auto& cid : rn0.children) {
      if (std::string mk = clone(cid, node_id); !mk.empty()) {
        new_direct_children.push_back(std::move(mk));
      }
    }
  }

  if (auto* target = doc.Find(node_id)) {
    target->body = rn0.body;
    target->thinking = rn0.thinking;
    target->extra_drawers = rn0.extra_drawers;
    if (!new_direct_children.empty()) {
      target->children.insert(target->children.begin(),
                              new_direct_children.begin(),
                              new_direct_children.end());
    }
  }
  detail::RebuildRawSourceWithOverrides(doc, overrides);
}

}  // namespace

namespace detail {

void ApplyPropertyUpdates(
    OrgNode& node,
    const std::vector<std::pair<std::string, std::string>>& updates) {
  for (const auto& [raw_k, raw_v] : updates) {
    const std::string key = util::ToUpperAscii(SanitizeSingleLine(raw_k));
    if (!IsValidPropKey(key)) {
      continue;
    }
    const std::string val = SanitizeSingleLine(raw_v);
    auto it = std::ranges::find_if(node.properties, [&](const auto& kv) {
      return util::EqualsIgnoreCaseAscii(kv.first, key);
    });
    if (it != node.properties.end()) {
      it->second = val;
    } else {
      node.properties.emplace_back(key, val);
    }
    if (util::EqualsIgnoreCaseAscii(key, "STATUS")) {
      node.status = ParseNodeStatus(val);
    } else if (util::EqualsIgnoreCaseAscii(key, "COLLAPSED")) {
      node.collapsed = util::EqualsIgnoreCaseAscii(val, "t") || val == "1" ||
                       util::EqualsIgnoreCaseAscii(val, "true");
    }
  }
}

std::string RebuildNodeHeaderWithProperties(const OrgNode& node,
                                            std::string_view existing_slice) {
  const size_t hdr_end = NodeHeaderEndOffset(existing_slice);
  std::vector<std::pair<std::string, std::string>> props = node.properties;
  const bool has_id = std::ranges::any_of(props, [](const auto& kv) {
    return util::EqualsIgnoreCaseAscii(kv.first, "ID");
  });
  // Never leak synthetic internal IDs (__line_N / __node_N) to disk.
  if (!has_id && !node.id.empty() && !IsSyntheticId(node.id)) {
    props.emplace(props.begin(), "ID", node.id);
  }
  std::string out = FormatHeadlineLine(node);
  if (const auto leading = FindLeadingPlanningLine(existing_slice)) {
    out.push_back('\n');
    out.append(existing_slice.substr(
        leading->line_start, leading->line_end_excl_nl - leading->line_start));
  }
  if (!props.empty()) {
    out += "\n:PROPERTIES:\n";
    for (const auto& [k, v] : props) {
      out.push_back(':');
      out += k;
      if (!v.empty()) {
        out += ": ";
        out += v;
      } else {
        out.push_back(':');
      }
      out.push_back('\n');
    }
    out += ":END:";
  }
  if (hdr_end < existing_slice.size()) {
    if (existing_slice[hdr_end] != '\n') {
      out.push_back('\n');
    }
    out.append(existing_slice.substr(hdr_end));
  }
  return out;
}

std::string FormatManagedNodeFull(const OrgNode& node,
                                  std::string_view thinking,
                                  std::string_view body) {
  std::vector<std::pair<std::string, std::string>> props = node.properties;
  const bool has_id = std::ranges::any_of(props, [](const auto& kv) {
    return util::EqualsIgnoreCaseAscii(kv.first, "ID");
  });
  if (!has_id && !node.id.empty() && !IsSyntheticId(node.id)) {
    props.emplace(props.begin(), "ID", node.id);
  }
  std::string out = FormatHeadlineLine(node);
  out += "\n:PROPERTIES:\n";
  for (const auto& [k, v] : props) {
    out.push_back(':');
    out += k;
    out += ": ";
    out += v;
    out.push_back('\n');
  }
  out += ":END:";
  if (!thinking.empty()) {
    out += "\n:THINKING:\n";
    std::string esc_t = EscapeOrgThinkingBody(thinking);
    while (!esc_t.empty() && esc_t.back() == '\n') {
      esc_t.pop_back();
    }
    out += esc_t;
    out += "\n:END:";
  }
  if (!body.empty()) {
    out.push_back('\n');
    std::string esc_b = (node.kind == NodeKind::Assistant)
                            ? NestOrgBodyHeadings(body, node.level)
                            : EscapeOrgBodyHeadings(body, node.level);
    while (!esc_b.empty() && esc_b.back() == '\n') {
      esc_b.pop_back();
    }
    out += esc_b;
  }
  return out;
}

}  // namespace detail

bool EnsurePersistentId(OrgDocument& doc,
                        std::string_view id,
                        std::string& out_id) {
  auto* node = doc.Find(id);
  if (!node) {
    return false;
  }
  if (const auto existing = GetProperty(*node, "ID");
      existing.has_value() && !existing->empty()) {
    out_id = node->id;
    return true;
  }
  const std::string old_id = node->id;
  const std::string new_id = GenerateNodeId(doc);
  const std::string updated_raw = InsertIdProperty(doc.NodeRawSlice(*node), new_id);
  const std::string parent_id = node->parent_id;
  const std::vector<std::string> children = node->children;

  auto handle = doc.nodes.extract(old_id);
  if (handle.empty()) {
    return false;
  }
  handle.key() = new_id;
  handle.mapped().id = new_id;
  auto id_it = std::ranges::find_if(
      handle.mapped().properties,
      [](const auto& kv) { return util::EqualsIgnoreCaseAscii(kv.first, "ID"); });
  if (id_it != handle.mapped().properties.end()) {
    id_it->second = new_id;
  } else {
    handle.mapped().properties.insert(handle.mapped().properties.begin(),
                                      {"ID", new_id});
  }
  doc.nodes.insert(std::move(handle));

  if (auto* siblings = SiblingVectorFor(doc, parent_id)) {
    for (auto& s : *siblings) {
      if (s == old_id) {
        s = new_id;
      }
    }
  }
  for (const auto& cid : children) {
    if (auto* child = doc.Find(cid)) {
      child->parent_id = new_id;
    }
  }
  detail::RebuildRawSourceWithOverrides(doc, {{new_id, updated_raw}});
  out_id = new_id;
  return true;
}

std::string AddChildNode(
    OrgDocument& doc,
    std::string_view parent_id,
    NodeKind kind,
    std::string_view title,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& extra_props) {
  if (parent_id.empty()) {
    return InsertNodeAt(doc, {}, doc.root_ids.size(), 1, kind, title, body,
                        extra_props);
  }
  const auto* parent = doc.Find(parent_id);
  if (!parent) {
    return {};
  }
  return InsertNodeAt(doc, parent_id, parent->children.size(), parent->level + 1,
                      kind, title, body, extra_props);
}

std::string AddSiblingNode(
    OrgDocument& doc,
    std::string_view sibling_id,
    NodeKind kind,
    std::string_view title,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& extra_props) {
  const auto* sib = doc.Find(sibling_id);
  if (!sib) {
    return InsertNodeAt(doc, {}, doc.root_ids.size(), 1, kind, title, body,
                        extra_props);
  }
  const std::string parent_id = sib->parent_id;
  const int level = sib->level;
  const auto* list = SiblingVectorFor(doc, parent_id);
  if (!list) {
    return InsertNodeAt(doc, {}, doc.root_ids.size(), 1, kind, title, body,
                        extra_props);
  }
  const auto it = std::ranges::find(*list, sibling_id);
  const size_t pos =
      (it == list->end()) ? list->size()
                          : static_cast<size_t>(it - list->begin()) + 1;
  return InsertNodeAt(doc, parent_id, pos, level, kind, title, body,
                      extra_props);
}

std::string AddMergeNode(OrgDocument& doc,
                         const std::vector<std::string>& source_ids,
                         std::string_view title) {
  std::vector<std::string> resolved;
  std::unordered_set<std::string> seen;
  for (const auto& raw_id : source_ids) {
    std::string pid;
    if (EnsurePersistentId(doc, raw_id, pid) && seen.insert(pid).second) {
      resolved.push_back(std::move(pid));
    }
  }
  if (resolved.size() < 2) {
    return {};
  }
  std::string merge_from;
  std::string links_line = "Merged branches:";
  for (size_t i = 0; i < resolved.size(); ++i) {
    if (i > 0) {
      merge_from.push_back(' ');
    }
    merge_from += resolved[i];
    links_line += " [[id:" + resolved[i] + "]]";
  }
  const std::vector<std::pair<std::string, std::string>> props = {
      {"MERGE_FROM", merge_from},
      {"MERGE_MODE", "branch"},
      {"MERGE_INCLUDE_TOOLS", "nil"},
  };
  return InsertNodeAt(doc, {}, doc.root_ids.size(), 1, NodeKind::Merge, title,
                      links_line, props);
}

bool RenameNode(OrgDocument& doc,
                std::string_view id,
                std::string_view new_title) {
  auto* node = doc.Find(id);
  if (!node) {
    return false;
  }
  node->title = detail::SanitizeSingleLine(new_title);
  const std::string updated = ReplaceFirstLine(
      doc.NodeRawSlice(*node), detail::FormatHeadlineLine(*node));
  detail::RebuildRawSourceWithOverrides(doc, {{node->id, updated}});
  return true;
}

bool ToggleNodeTag(OrgDocument& doc,
                   std::string_view id,
                   std::string_view tag) {
  auto* node = doc.Find(id);
  if (!node || tag.empty()) {
    return false;
  }
  if (const auto it = std::ranges::find(node->tags, tag);
      it != node->tags.end()) {
    node->tags.erase(it);
  } else {
    node->tags.emplace_back(tag);
  }
  const std::string updated = ReplaceFirstLine(
      doc.NodeRawSlice(*node), detail::FormatHeadlineLine(*node));
  detail::RebuildRawSourceWithOverrides(doc, {{node->id, updated}});
  return true;
}

bool MoveSubtree(OrgDocument& doc, std::string_view id, int direction) {
  if (direction == 0) {
    return false;
  }
  const auto* node = doc.Find(id);
  if (!node) {
    return false;
  }
  auto* siblings = SiblingVectorFor(doc, node->parent_id);
  if (!siblings) {
    return false;
  }
  const auto it = std::ranges::find(*siblings, node->id);
  if (it == siblings->end()) {
    return false;
  }
  const ptrdiff_t idx = it - siblings->begin();
  const ptrdiff_t target = idx + (direction > 0 ? 1 : -1);
  if (target < 0 || target >= static_cast<ptrdiff_t>(siblings->size())) {
    return false;
  }
  std::swap((*siblings)[static_cast<size_t>(idx)],
            (*siblings)[static_cast<size_t>(target)]);
  RebuildRawSource(doc);
  return true;
}

bool PromoteSubtree(OrgDocument& doc, std::string_view id) {
  auto* node = doc.Find(id);
  if (!node || node->level <= 1) {
    return false;
  }
  const std::string node_id = node->id;
  const std::string parent_id = node->parent_id;
  const int new_level = node->level - 1;

  if (!parent_id.empty()) {
    auto* parent = doc.Find(parent_id);
    if (!parent) {
      return false;
    }
    if (new_level <= parent->level) {
      const std::string grand_id = parent->parent_id;
      auto* grand_sibs = SiblingVectorFor(doc, grand_id);
      if (!grand_sibs) {
        return false;
      }
      const auto pit = std::ranges::find(*grand_sibs, parent_id);
      const auto nit = std::ranges::find(parent->children, node_id);
      if (pit == grand_sibs->end() || nit == parent->children.end()) {
        return false;
      }
      parent->children.erase(nit);
      grand_sibs->insert(pit + 1, node_id);
      node->parent_id = grand_id;
    }
  }

  std::unordered_map<std::string, std::string> overrides;
  ShiftSubtreeLevels(doc, node_id, -1, overrides);

  // Adopt immediately following deeper siblings in the destination sibling
  // vector so the in-memory AST matches ParseOrg on skipped-level documents.
  if (auto* promoted = doc.Find(node_id)) {
    if (auto* dest_sibs = SiblingVectorFor(doc, promoted->parent_id)) {
      const auto it = std::ranges::find(*dest_sibs, node_id);
      if (it != dest_sibs->end()) {
        auto next_it = it + 1;
        while (next_it != dest_sibs->end()) {
          auto* sib = doc.Find(*next_it);
          if (!sib || sib->level <= promoted->level) {
            break;
          }
          sib->parent_id = node_id;
          promoted->children.push_back(*next_it);
          next_it = dest_sibs->erase(next_it);
        }
      }
    }
  }

  detail::RebuildRawSourceWithOverrides(doc, overrides);
  return true;
}

bool DemoteSubtree(OrgDocument& doc, std::string_view id) {
  auto* node = doc.Find(id);
  if (!node) {
    return false;
  }
  const std::string node_id = node->id;
  auto* siblings = SiblingVectorFor(doc, node->parent_id);
  if (!siblings) {
    return false;
  }
  const auto it = std::ranges::find(*siblings, node_id);
  if (it == siblings->end() || it == siblings->begin()) {
    return false;
  }
  const std::string prev_id = *(it - 1);
  auto* prev = doc.Find(prev_id);
  if (!prev) {
    return false;
  }
  if (node->level + 1 > prev->level) {
    siblings->erase(it);
    prev->collapsed = false;
    prev->children.push_back(node_id);
    node->parent_id = prev_id;
  }

  std::unordered_map<std::string, std::string> overrides;
  ShiftSubtreeLevels(doc, node_id, 1, overrides);
  detail::RebuildRawSourceWithOverrides(doc, overrides);
  return true;
}

bool DeleteSubtree(OrgDocument& doc, std::string_view id) {
  const auto* node = doc.Find(id);
  if (!node) {
    return false;
  }
  const std::string node_id = node->id;
  auto* siblings = SiblingVectorFor(doc, node->parent_id);
  if (!siblings) {
    return false;
  }
  const auto it = std::ranges::find(*siblings, node_id);
  if (it == siblings->end()) {
    return false;
  }
  siblings->erase(it);
  EraseSubtreeNodes(doc, node_id);
  RebuildRawSource(doc);
  return true;
}

bool IsPureRawSubtree(const OrgDocument& doc, std::string_view id) {
  std::unordered_set<std::string_view> visited;
  auto dfs = [&](this auto&& self, std::string_view nid) -> bool {
    const auto* node = doc.Find(nid);
    if (!node || node->kind != NodeKind::Raw || !visited.insert(node->id).second) {
      return false;
    }
    return std::ranges::all_of(node->children,
                               [&](std::string_view cid) { return self(cid); });
  };
  return dfs(id);
}

std::string EditableRegionRoot(const OrgDocument& doc,
                               std::string_view id,
                               std::string_view stop_at_root_id) {
  const auto* start = doc.Find(id);
  if (!start || !IsNodeEditable(start->kind)) {
    return {};
  }
  std::string cur = start->id;
  std::unordered_set<std::string> visited;
  visited.insert(cur);
  while (cur != stop_at_root_id) {
    const auto* node = doc.Find(cur);
    if (!node || node->parent_id.empty() ||
        !visited.insert(node->parent_id).second) {
      break;
    }
    const auto* parent = doc.Find(node->parent_id);
    if (!parent || !IsNodeEditable(parent->kind)) {
      break;
    }
    bool in_leading_raw_prefix = false;
    for (const auto& cid : parent->children) {
      if (!IsPureRawSubtree(doc, cid)) {
        break;
      }
      if (cid == cur) {
        in_leading_raw_prefix = true;
        break;
      }
    }
    if (!in_leading_raw_prefix) {
      break;
    }
    cur = parent->id;
  }
  return cur;
}

size_t LeadingEditableRawChildCount(const OrgDocument& doc,
                                    std::string_view root_id) {
  const auto* root = doc.Find(root_id);
  if (!root || !IsNodeEditable(root->kind)) {
    return 0;
  }
  size_t count = 0;
  for (const auto& cid : root->children) {
    if (!IsPureRawSubtree(doc, cid)) {
      break;
    }
    ++count;
  }
  return count;
}

size_t SubtreeNodeCount(const OrgDocument& doc, std::string_view id) {
  std::unordered_set<std::string_view> visited;
  auto dfs = [&](this auto&& self, std::string_view nid) -> size_t {
    const auto* node = doc.Find(nid);
    if (!node || !visited.insert(node->id).second) {
      return 0;
    }
    size_t total = 1;
    for (const auto& cid : node->children) {
      total += self(cid);
    }
    return total;
  };
  return dfs(id);
}

std::string GetDocumentPreamble(const OrgDocument& doc) {
  size_t count = doc.preamble_lines.size();
  while (count > 0 && util::TrimAllWs(doc.preamble_lines[count - 1]).empty()) {
    --count;
  }
  std::string out;
  for (size_t i = 0; i < count; ++i) {
    if (i > 0) {
      out.push_back('\n');
    }
    out += doc.preamble_lines[i];
  }
  return out;
}

void SetDocumentPreamble(OrgDocument& doc, std::string_view new_preamble) {
  std::vector<std::string> lines;
  for (std::string_view line : util::SplitLinesView(new_preamble)) {
    lines.emplace_back(line);
  }
  while (!lines.empty() && util::TrimAllWs(lines.back()).empty()) {
    lines.pop_back();
  }

  bool has_heading = false;
  std::vector<std::pair<std::string, std::string>> keywords;
  for (const auto& line : lines) {
    size_t stars = 0;
    while (stars < line.size() && line[stars] == '*') {
      ++stars;
    }
    if (stars > 0 && stars < line.size() && line[stars] == ' ') {
      has_heading = true;
    }
    if (line.size() > 2 && line[0] == '#' && line[1] == '+') {
      const size_t colon = line.find(':', 2);
      if (colon != std::string::npos && colon > 2) {
        const std::string_view key = std::string_view(line).substr(2, colon - 2);
        if (key.find(' ') == std::string_view::npos) {
          keywords.emplace_back(
              util::ToUpperAscii(key),
              std::string(util::TrimAllWs(std::string_view(line).substr(colon + 1))));
        }
      }
    }
  }
  doc.preamble_lines = std::move(lines);
  doc.file_keywords = std::move(keywords);
  RebuildRawSource(doc);
  if (has_heading) {
    std::string saved_blob = std::move(doc.embedded_undo_tree_blob);
    std::string saved_disk = std::move(doc.raw_disk_source);
    doc = ParseOrg(doc.raw_source);
    doc.embedded_undo_tree_blob = std::move(saved_blob);
    doc.raw_disk_source = std::move(saved_disk);
  }
}

bool UpsertFileKeyword(OrgDocument& doc,
                       std::string_view key,
                       std::string_view value) {
  const std::string upper_key = util::ToUpperAscii(util::TrimAllWs(key));
  if (upper_key.empty() ||
      upper_key.find_first_of(" \t\r\n:") != std::string::npos) {
    return false;
  }
  const std::string clean_val = detail::SanitizeSingleLine(value);
  std::vector<std::string> lines = doc.preamble_lines;
  while (!lines.empty() && util::TrimAllWs(lines.back()).empty()) {
    lines.pop_back();
  }
  bool found = false;
  bool changed = false;
  for (auto it = lines.begin(); it != lines.end();) {
    if (it->size() > 2 && (*it)[0] == '#' && (*it)[1] == '+') {
      const size_t colon = it->find(':', 2);
      if (colon != std::string::npos && colon > 2) {
        const std::string_view k = std::string_view(*it).substr(2, colon - 2);
        if (util::EqualsIgnoreCaseAscii(k, upper_key)) {
          if (clean_val.empty()) {
            it = lines.erase(it);
            changed = true;
            found = true;
            continue;
          }
          const std::string replacement = "#+" + upper_key + ": " + clean_val;
          if (!found) {
            if (*it != replacement) {
              *it = replacement;
              changed = true;
            }
            found = true;
            ++it;
          } else {
            it = lines.erase(it);
            changed = true;
          }
          continue;
        }
      }
    }
    ++it;
  }
  if (!found && !clean_val.empty()) {
    lines.push_back("#+" + upper_key + ": " + clean_val);
    changed = true;
  }
  if (!changed) {
    return false;
  }
  std::string joined;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) {
      joined.push_back('\n');
    }
    joined += lines[i];
  }
  SetDocumentPreamble(doc, joined);
  return true;
}

size_t RecoverStaleRunningNodes(OrgDocument& doc) {
  std::unordered_map<std::string, std::string> overrides;
  size_t recovered = 0;
  for (auto& [id, node] : doc.nodes) {
    if (node.status != NodeStatus::Running &&
        node.status != NodeStatus::AwaitingApproval) {
      continue;
    }
    const std::string_view title = util::TrimAllWs(node.title);
    const bool placeholder_title =
        util::EqualsIgnoreCaseAscii(title, "THINKING") ||
        util::EqualsIgnoreCaseAscii(title, "STREAMING") ||
        util::EqualsIgnoreCaseAscii(title, "WAITING") ||
        util::EqualsIgnoreCaseAscii(title, "RUNNING");
    detail::ApplyPropertyUpdates(node, {{"STATUS", "cancelled"}});
    if (placeholder_title) {
      node.title = "Interrupted";
    }
    overrides.emplace(
        id, detail::RebuildNodeHeaderWithProperties(node, doc.NodeRawSlice(node)));
    ++recovered;
  }
  if (!overrides.empty()) {
    detail::RebuildRawSourceWithOverrides(doc, overrides);
  }
  return recovered;
}

bool UpsertNodeProperties(
    OrgDocument& doc,
    std::string_view id,
    const std::vector<std::pair<std::string, std::string>>& updates) {
  OrgNode* node = doc.Find(id);
  if (!node || updates.empty()) {
    return false;
  }
  const auto prev_props = node->properties;
  detail::ApplyPropertyUpdates(*node, updates);
  if (node->properties == prev_props) {
    return false;
  }
  const std::string updated_slice =
      detail::RebuildNodeHeaderWithProperties(*node, doc.NodeRawSlice(*node));
  detail::RebuildRawSourceWithOverrides(doc, {{node->id, updated_slice}});
  return true;
}

bool RemoveNodeProperty(OrgDocument& doc,
                        std::string_view id,
                        std::string_view key) {
  OrgNode* node = doc.Find(id);
  const std::string norm = util::ToUpperAscii(detail::SanitizeSingleLine(key));
  if (!node || norm.empty() || util::EqualsIgnoreCaseAscii(norm, "ID")) {
    return false;
  }
  const size_t removed = std::erase_if(node->properties, [&](const auto& kv) {
    return util::EqualsIgnoreCaseAscii(kv.first, norm);
  });
  if (removed == 0) {
    return false;
  }
  if (util::EqualsIgnoreCaseAscii(norm, "STATUS")) {
    node->status = NodeStatus::None;
  } else if (util::EqualsIgnoreCaseAscii(norm, "COLLAPSED")) {
    node->collapsed = false;
  }
  const std::string updated_slice =
      detail::RebuildNodeHeaderWithProperties(*node, doc.NodeRawSlice(*node));
  detail::RebuildRawSourceWithOverrides(doc, {{node->id, updated_slice}});
  return true;
}

bool UpdateAssistantNodeInPlace(
    OrgDocument& doc,
    std::string_view id,
    std::string_view title,
    std::string_view thinking,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& prop_updates,
    size_t& out_old_slice_len,
    std::string& out_formatted,
    std::ptrdiff_t& out_delta) {
  OrgNode* node = doc.Find(id);
  if (!node) {
    return false;
  }
  node->title = detail::SanitizeSingleLine(title);
  node->thinking.assign(thinking);
  node->body.assign(body);
  detail::ApplyPropertyUpdates(*node, prop_updates);

  const std::string_view old_slice = doc.NodeRawSlice(*node);
  const size_t start = node->own_start_byte;
  out_old_slice_len = old_slice.size();
  const size_t old_end = start + out_old_slice_len;
  out_formatted = detail::FormatManagedNodeFull(*node, thinking, body);
  out_delta = static_cast<std::ptrdiff_t>(out_formatted.size()) -
              static_cast<std::ptrdiff_t>(out_old_slice_len);

  if (out_old_slice_len > 0 && old_end <= doc.raw_source.size()) {
    doc.raw_source.replace(start, out_old_slice_len, out_formatted);
    if (out_delta != 0) {
      for (auto& [nid, n] : doc.nodes) {
        if (nid == node->id) {
          n.own_end_byte = static_cast<size_t>(
              static_cast<std::ptrdiff_t>(n.own_end_byte) + out_delta);
          continue;
        }
        if (n.own_start_byte >= old_end) {
          n.own_start_byte = static_cast<size_t>(
              static_cast<std::ptrdiff_t>(n.own_start_byte) + out_delta);
        }
        if (n.own_end_byte >= old_end) {
          n.own_end_byte = static_cast<size_t>(
              static_cast<std::ptrdiff_t>(n.own_end_byte) + out_delta);
        }
      }
    }
  } else {
    detail::RebuildRawSourceWithOverrides(doc, {{node->id, out_formatted}});
  }
  return true;
}

bool MaterializeNodeSubheadings(OrgDocument& doc, std::string_view id) {
  const auto* node = doc.Find(id);
  if (!node) {
    return false;
  }
  const std::string_view slice = doc.NodeRawSlice(*node);
  if (slice.find("\n*") == std::string_view::npos) {
    return false;
  }
  const std::string node_id = node->id;
  const OrgDocument reparsed = ParseOrg(slice);
  if (reparsed.root_ids.size() != 1) {
    return false;
  }
  const auto* rn0 = reparsed.Find(reparsed.root_ids.front());
  if (!rn0 || rn0->children.empty()) {
    return false;
  }
  SpliceReparsedNodeChildren(doc, node_id, reparsed, *rn0);
  return true;
}

std::string GetNodeRawBody(const OrgDocument& doc, std::string_view id) {
  const auto* node = doc.Find(id);
  if (!node) {
    return {};
  }
  const std::string_view slice = doc.NodeRawSlice(*node);
  const size_t hdr = NodeHeaderEndOffset(slice);
  if (hdr >= slice.size()) {
    return {};
  }
  size_t start = hdr;
  if (slice[start] == '\n') {
    ++start;
  }
  return std::string(slice.substr(start));
}

std::string GetNodeRawSubtreeBody(const OrgDocument& doc,
                                  std::string_view root_id,
                                  size_t consumed_child_count) {
  const auto* root = doc.Find(root_id);
  if (!root) {
    return {};
  }
  const size_t consumed = std::min(consumed_child_count, root->children.size());
  if (consumed == 0) {
    return GetNodeRawBody(doc, root_id);
  }
  const std::string last_id =
      RightmostDescendantId(doc, root->children[consumed - 1]);
  const auto* last_desc = doc.Find(last_id);
  if (!last_desc || root->own_start_byte > doc.raw_source.size()) {
    return GetNodeRawBody(doc, root_id);
  }
  const size_t last_end = std::min(last_desc->own_end_byte, doc.raw_source.size());
  const std::string_view root_slice = doc.NodeRawSlice(*root);
  const size_t abs_hdr =
      std::min(root->own_start_byte + NodeHeaderEndOffset(root_slice), last_end);
  const size_t body_start =
      (abs_hdr < last_end && doc.raw_source[abs_hdr] == '\n') ? abs_hdr + 1
                                                              : abs_hdr;
  return doc.raw_source.substr(body_start, last_end - body_start);
}

bool SetNodeRawBody(OrgDocument& doc,
                    std::string_view id,
                    std::string_view new_raw_body) {
  return SetNodeRawSubtreeBody(doc, id, 0, new_raw_body);
}

bool SetNodeRawSubtreeBody(OrgDocument& doc,
                           std::string_view root_id,
                           size_t consumed_child_count,
                           std::string_view new_raw_body) {
  auto* node = doc.Find(root_id);
  if (!node || !IsNodeEditable(node->kind)) {
    return false;
  }
  const std::string node_id = node->id;
  const int node_level = node->level;
  const size_t consumed = std::min(consumed_child_count, node->children.size());
  const std::string_view slice = doc.NodeRawSlice(*node);
  const size_t hdr = NodeHeaderEndOffset(slice);
  std::string updated(slice.substr(0, hdr));

  if (consumed > 0) {
    const std::vector<std::string> to_erase(
        node->children.begin(),
        node->children.begin() + static_cast<ptrdiff_t>(consumed));
    node->children.erase(
        node->children.begin(),
        node->children.begin() + static_cast<ptrdiff_t>(consumed));
    for (const auto& cid : to_erase) {
      EraseSubtreeNodes(doc, cid);
    }
  }

  std::string escaped = EscapeOrgBodyHeadings(new_raw_body, node_level);
  while (!escaped.empty() && escaped.back() == '\n') {
    escaped.pop_back();
  }
  if (!escaped.empty()) {
    updated.push_back('\n');
    updated.append(escaped);
  }
  OrgDocument reparsed = ParseOrg(updated);
  if (reparsed.root_ids.size() > 1) {
    // Defense-in-depth: never silently drop extra roots if any heading in the
    // edited body escaped at <= node_level. Comma-escape all remaining root
    // boundary lines inside `escaped` and re-parse once.
    std::string safe_body;
    safe_body.reserve(escaped.size() + reparsed.root_ids.size() * 2);
    size_t pos = 0;
    while (pos <= escaped.size()) {
      const size_t nl = escaped.find('\n', pos);
      const std::string_view ln = (nl == std::string_view::npos)
                                      ? std::string_view(escaped).substr(pos)
                                      : std::string_view(escaped).substr(pos, nl - pos);
      size_t stars = 0;
      while (stars < ln.size() && ln[stars] == '*') {
        ++stars;
      }
      if (stars > 0 && static_cast<int>(stars) <= node_level &&
          stars < ln.size() && ln[stars] == ' ') {
        safe_body.push_back(',');
      }
      safe_body.append(ln);
      if (nl == std::string_view::npos) break;
      safe_body.push_back('\n');
      pos = nl + 1;
    }
    updated.assign(slice.substr(0, hdr));
    if (!safe_body.empty()) {
      updated.push_back('\n');
      updated.append(safe_body);
    }
    reparsed = ParseOrg(updated);
  }
  if (reparsed.root_ids.empty()) {
    detail::RebuildRawSourceWithOverrides(doc, {{node_id, updated}});
    return true;
  }
  const auto* rn0 = reparsed.Find(reparsed.root_ids.front());
  if (!rn0) {
    detail::RebuildRawSourceWithOverrides(doc, {{node_id, updated}});
    return true;
  }

  SpliceReparsedNodeChildren(doc, node_id, reparsed, *rn0);
  return true;
}

std::string AppendNodeLine(OrgDocument& doc,
                           std::string_view id,
                           std::string_view line,
                           std::string_view fallback_title) {
  const std::string single = detail::SanitizeSingleLine(line);
  if (single.empty()) {
    return {};
  }
  const std::string clean = EscapeOrgBodyHeadings(single);
  auto* node = doc.Find(id);
  if (!node) {
    return AddChildNode(doc, {}, NodeKind::User, fallback_title, clean);
  }
  std::string updated(doc.NodeRawSlice(*node));
  if (!updated.empty() && updated.back() != '\n') {
    updated.push_back('\n');
  }
  updated += clean;
  if (!node->body.empty() && node->body.back() != '\n') {
    node->body.push_back('\n');
  }
  node->body += clean;
  const std::string node_id = node->id;
  detail::RebuildRawSourceWithOverrides(doc, {{node_id, updated}});
  return node_id;
}

}  // namespace orgness::org
