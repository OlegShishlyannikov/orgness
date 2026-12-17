#include "org/document.hpp"
#include "org/internal.hpp"
#include "util/atomic_fs.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <chrono>
#include <ranges>
#include <tuple>
#include <unordered_set>

namespace orgness::org {

namespace detail {

std::atomic<uint64_t>& GlobalIdSeq() noexcept {
  static std::atomic<uint64_t> seq{1};
  return seq;
}

bool IsSyntheticId(std::string_view id) noexcept {
  return id.starts_with("__line_") || id.starts_with("__node_");
}

std::string SanitizeSingleLine(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    out.push_back((c == '\r' || c == '\n') ? ' ' : c);
  }
  return std::string(util::TrimWs(out));
}

std::string FormatHeadlineLine(const OrgNode& node) {
  std::string line(static_cast<size_t>(std::max(1, node.level)), '*');
  line.push_back(' ');
  const std::string_view kind = NodeKindLabel(node.kind);
  if (!kind.empty()) {
    line += kind;
    if (!node.title.empty()) {
      line.push_back(' ');
    }
  }
  line += node.title;
  if (!node.tags.empty()) {
    line += " :";
    for (const auto& t : node.tags) {
      line += t;
      line.push_back(':');
    }
  }
  return line;
}

std::string FormatNewNodeRaw(
    const OrgNode& node,
    const std::vector<std::pair<std::string, std::string>>& props,
    std::string_view body) {
  std::string out = FormatHeadlineLine(node);
  out += "\n:PROPERTIES:\n";
  for (const auto& [k, v] : props) {
    const std::string clean_k = SanitizeSingleLine(k);
    if (clean_k.empty() || clean_k.find(':') != std::string::npos) {
      continue;
    }
    out.push_back(':');
    out += clean_k;
    out += ": ";
    out += SanitizeSingleLine(v);
    out.push_back('\n');
  }
  out += ":END:";
  if (!body.empty()) {
    out.push_back('\n');
    out.append(body);
  }
  return out;
}

void RebuildRawSourceWithOverrides(
    OrgDocument& doc,
    const std::unordered_map<std::string, std::string>& overrides) {
  std::string next;
  next.reserve(doc.raw_source.size() + 256);

  size_t preamble_count = doc.preamble_lines.size();
  while (preamble_count > 0 &&
         util::TrimAllWs(doc.preamble_lines[preamble_count - 1]).empty()) {
    --preamble_count;
  }
  for (size_t i = 0; i < preamble_count; ++i) {
    next += doc.preamble_lines[i];
    next.push_back('\n');
  }

  std::vector<std::tuple<std::string, size_t, size_t>> new_spans;
  new_spans.reserve(doc.nodes.size());

  TraversePreOrder(doc, [&](const OrgNode& node) {
    std::string_view slice;
    if (const auto oit = overrides.find(node.id); oit != overrides.end()) {
      slice = oit->second;
    } else {
      slice = doc.NodeRawSlice(node);
    }
    if (!next.empty()) {
      if (next.back() != '\n') {
        next.push_back('\n');
      }
      next.push_back('\n');
    }
    const size_t start = next.size();
    next.append(slice);
    const size_t end = next.size();
    new_spans.emplace_back(node.id, start, end);
  });

  if (!next.empty() && next.back() != '\n') {
    next.push_back('\n');
  }

  doc.raw_source = std::move(next);
  for (const auto& [id, start, end] : new_spans) {
    if (auto* node = doc.Find(id)) {
      node->own_start_byte = start;
      node->own_end_byte = end;
    }
  }
}

}  // namespace detail

std::optional<std::string_view> OrgDocument::GetFileKeyword(
    std::string_view key) const {
  const auto it = std::ranges::find_if(file_keywords, [&](const auto& kv) {
    return util::EqualsIgnoreCaseAscii(kv.first, key);
  });
  return it == file_keywords.end() ? std::nullopt
                                   : std::optional<std::string_view>(it->second);
}

std::string_view OrgDocument::NodeRawSlice(const OrgNode& node) const {
  if (node.own_start_byte >= raw_source.size() ||
      node.own_end_byte <= node.own_start_byte) {
    return {};
  }
  size_t end = std::min(node.own_end_byte, raw_source.size());
  while (end > node.own_start_byte) {
    const size_t nl = raw_source.rfind('\n', end - 1);
    const size_t ls =
        (nl == std::string::npos || nl < node.own_start_byte) ? node.own_start_byte
                                                              : nl + 1;
    const std::string_view line(raw_source.data() + ls, end - ls);
    if (!util::TrimAllWs(line).empty()) {
      break;
    }
    end = (nl == std::string::npos || nl < node.own_start_byte)
              ? node.own_start_byte
              : nl;
  }
  while (end > node.own_start_byte &&
         (raw_source[end - 1] == '\r' || raw_source[end - 1] == '\n')) {
    --end;
  }
  return std::string_view(raw_source).substr(node.own_start_byte,
                                             end - node.own_start_byte);
}

bool OrgDocument::HasAnyMergeEdges() const {
  return std::ranges::any_of(nodes, [](const auto& kv) {
    return !GetMergeParents(kv.second).empty();
  });
}

std::string_view NodeKindLabel(NodeKind kind) {
  switch (kind) {
    case NodeKind::System:
      return "SYSTEM";
    case NodeKind::User:
      return "USER";
    case NodeKind::Assistant:
      return "ASSISTANT";
    case NodeKind::Step:
      return "STEP";
    case NodeKind::Tool:
      return "TOOL";
    case NodeKind::Merge:
      return "MERGE";
    case NodeKind::Summary:
      return "SUMMARY";
    case NodeKind::Raw:
      return "";
  }
  return "";
}

bool IsNodeEditable(NodeKind kind) {
  switch (kind) {
    case NodeKind::System:
    case NodeKind::User:
    case NodeKind::Merge:
    case NodeKind::Summary:
    case NodeKind::Raw:
      return true;
    case NodeKind::Assistant:
    case NodeKind::Step:
    case NodeKind::Tool:
      return false;
  }
  return false;
}

bool IsNodeReadOnly(const OrgDocument& doc, std::string_view id) {
  const OrgNode* cur = doc.Find(id);
  std::unordered_set<std::string_view> seen;
  while (cur && seen.insert(cur->id).second) {
    if (cur->kind != NodeKind::Raw) {
      return !IsNodeEditable(cur->kind);
    }
    cur = cur->parent_id.empty() ? nullptr : doc.Find(cur->parent_id);
  }
  return false;
}

NodeStatus ParseNodeStatus(std::string_view value) {
  if (util::EqualsIgnoreCaseAscii(value, "running")) {
    return NodeStatus::Running;
  }
  if (util::EqualsIgnoreCaseAscii(value, "awaiting_approval") ||
      util::EqualsIgnoreCaseAscii(value, "waiting")) {
    return NodeStatus::AwaitingApproval;
  }
  if (util::EqualsIgnoreCaseAscii(value, "done")) {
    return NodeStatus::Done;
  }
  if (util::EqualsIgnoreCaseAscii(value, "cancelled") ||
      util::EqualsIgnoreCaseAscii(value, "canceled")) {
    return NodeStatus::Cancelled;
  }
  if (util::EqualsIgnoreCaseAscii(value, "error")) {
    return NodeStatus::Error;
  }
  return NodeStatus::None;
}

std::string_view NodeStatusLabel(NodeStatus status) {
  switch (status) {
    case NodeStatus::Running:
      return "running";
    case NodeStatus::AwaitingApproval:
      return "awaiting_approval";
    case NodeStatus::Done:
      return "done";
    case NodeStatus::Cancelled:
      return "cancelled";
    case NodeStatus::Error:
      return "error";
    case NodeStatus::None:
      return "";
  }
  return "";
}

std::optional<std::string_view> GetProperty(const OrgNode& node,
                                            std::string_view key) {
  const auto it = std::ranges::find_if(node.properties, [&](const auto& kv) {
    return util::EqualsIgnoreCaseAscii(kv.first, key);
  });
  return it == node.properties.end()
             ? std::nullopt
             : std::optional<std::string_view>(it->second);
}

bool HasTag(const OrgNode& node, std::string_view tag) {
  return std::ranges::find(node.tags, tag) != node.tags.end();
}

TodoKeywordConfig ParseTodoConfig(const OrgDocument& doc) {
  TodoKeywordConfig cfg;
  bool any_declared = false;
  for (const auto& [k, v] : doc.file_keywords) {
    if (!util::EqualsIgnoreCaseAscii(k, "TODO") &&
        !util::EqualsIgnoreCaseAscii(k, "SEQ_TODO") &&
        !util::EqualsIgnoreCaseAscii(k, "TYP_TODO")) {
      continue;
    }
    any_declared = true;
    bool after_bar = false;
    std::vector<std::string> line_tokens;
    size_t pos = 0;
    while (pos < v.size()) {
      while (pos < v.size() && util::IsAsciiHorizSpace(v[pos])) {
        ++pos;
      }
      const size_t start = pos;
      while (pos < v.size() && !util::IsAsciiHorizSpace(v[pos])) {
        ++pos;
      }
      if (pos <= start) {
        continue;
      }
      std::string_view tok = std::string_view(v).substr(start, pos - start);
      if (tok == "|") {
        after_bar = true;
        continue;
      }
      if (const size_t lp = tok.find('('); lp != std::string_view::npos) {
        tok = tok.substr(0, lp);
      }
      if (tok.empty()) {
        continue;
      }
      const std::string s(tok);
      if (std::ranges::find(cfg.sequence, s) == cfg.sequence.end()) {
        cfg.sequence.push_back(s);
      }
      auto& bucket = after_bar ? cfg.done : cfg.active;
      if (std::ranges::find(bucket, s) == bucket.end()) {
        bucket.push_back(s);
      }
      line_tokens.push_back(s);
    }
    // Org convention: if a #+TODO line has no "|", its last keyword is DONE.
    if (!after_bar && !line_tokens.empty()) {
      const std::string last = line_tokens.back();
      std::erase(cfg.active, last);
      if (std::ranges::find(cfg.done, last) == cfg.done.end()) {
        cfg.done.push_back(last);
      }
    }
  }
  if (!any_declared || cfg.sequence.empty()) {
    cfg.active = {"TODO"};
    cfg.done = {"DONE"};
    cfg.sequence = {"TODO", "DONE"};
  }
  return cfg;
}

std::string GenerateNodeId(const OrgDocument& doc) {
  auto encode_base36 = [](uint64_t v) {
    static constexpr char kDigits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    if (v == 0) return std::string("0");
    std::string out;
    while (v > 0) {
      out.push_back(kDigits[v % 36]);
      v /= 36;
    }
    std::ranges::reverse(out);
    return out;
  };
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const std::string ts =
      encode_base36(static_cast<uint64_t>(std::max<int64_t>(0, now_ms)));
  for (;;) {
    const uint64_t seq =
        detail::GlobalIdSeq().fetch_add(1, std::memory_order_relaxed);
    std::string candidate = "n-" + ts + "-" + encode_base36(seq);
    if (!doc.nodes.contains(candidate)) {
      return candidate;
    }
  }
}

void RebuildRawSource(OrgDocument& doc) {
  detail::RebuildRawSourceWithOverrides(doc, {});
}

std::string GetTrimmedCwdKeyword(const OrgDocument& doc) {
  const auto raw = doc.GetFileKeyword("CWD");
  if (!raw.has_value()) {
    return {};
  }
  std::string_view sv = util::TrimAllWs(*raw);
  if (sv.size() >= 2 && ((sv.front() == '"' && sv.back() == '"') ||
                         (sv.front() == '\'' && sv.back() == '\''))) {
    sv.remove_prefix(1);
    sv.remove_suffix(1);
  }
  return std::string(sv);
}

std::filesystem::path ResolveSessionCwd(
    const OrgDocument& doc,
    const std::filesystem::path& session_dir,
    const std::filesystem::path& fallback_cwd) {
  const std::string raw = GetTrimmedCwdKeyword(doc);
  std::filesystem::path p;
  if (raw.empty()) {
    p = fallback_cwd.empty() ? session_dir : fallback_cwd;
  } else {
    p = util::ExpandTilde(raw);
    if (p.is_relative()) {
      const auto& base = session_dir.empty() ? fallback_cwd : session_dir;
      if (!base.empty()) {
        p = base / p;
      }
    }
  }
  if (p.empty()) {
    return p;
  }
  p = p.lexically_normal();
  while (p.has_relative_path() &&
         (p.filename().empty() || p.filename() == ".")) {
    const auto parent = p.parent_path();
    if (parent.empty() || parent == p) {
      break;
    }
    p = parent;
  }
  return p;
}

}  // namespace orgness::org
