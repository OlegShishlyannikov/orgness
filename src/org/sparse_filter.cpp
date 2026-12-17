#include "org/sparse_filter.hpp"

#include "util/text.hpp"

#include <algorithm>
#include <ranges>
#include <unordered_set>

namespace orgness::org {

namespace {

std::string NormalizeStatusValue(std::string_view raw) {
  std::string folded = util::FoldCaseUtf8(raw);
  if (folded == "canceled") {
    return "cancelled";
  }
  return folded;
}

std::string_view CanonicalNodeStatus(NodeStatus status) {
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
      return {};
  }
  return {};
}

std::string_view RoleFilterLabel(NodeKind kind) {
  return (kind == NodeKind::Raw) ? std::string_view("raw") : NodeKindLabel(kind);
}

std::unordered_set<std::string, TransparentStringHash, std::equal_to<>>
CollectTodoKeywordSet(const OrgDocument& doc) {
  std::unordered_set<std::string, TransparentStringHash, std::equal_to<>> out = {
      "TODO", "DONE"};
  for (const auto& kw : ParseTodoConfig(doc).sequence) {
    out.insert(kw);
  }
  return out;
}

std::string_view ExtractTodoKeywordWithSet(
    const OrgNode& node,
    const std::unordered_set<std::string,
                             TransparentStringHash,
                             std::equal_to<>>& keywords) {
  if (node.kind != NodeKind::Raw || node.title.empty()) {
    return {};
  }
  const std::string_view title(node.title);
  size_t end = 0;
  while (end < title.size() && !util::IsAsciiSpace(title[end])) {
    ++end;
  }
  const std::string_view first = title.substr(0, end);
  return (!first.empty() && keywords.contains(first)) ? first
                                                      : std::string_view{};
}

}  // namespace

std::string FoldCaseUtf8(std::string_view input) {
  return util::FoldCaseUtf8(input);
}

std::string_view ExtractTodoKeyword(const OrgDocument& doc,
                                    const OrgNode& node) {
  const auto keywords = CollectTodoKeywordSet(doc);
  return ExtractTodoKeywordWithSet(node, keywords);
}

SparseQuery ParseSparseQuery(std::string_view input) {
  SparseQuery query;
  size_t i = 0;
  while (i < input.size()) {
    while (i < input.size() && util::IsAsciiSpace(input[i])) {
      ++i;
    }
    if (i >= input.size()) {
      break;
    }
    bool negated = false;
    if (input[i] == '-') {
      negated = true;
      ++i;
      if (i >= input.size() || util::IsAsciiSpace(input[i])) {
        continue;
      }
    }
    bool quoted = false;
    std::string raw;
    if (input[i] == '"') {
      quoted = true;
      ++i;
      while (i < input.size() && input[i] != '"') {
        if (input[i] == '\\' && i + 1 < input.size() &&
            (input[i + 1] == '"' || input[i + 1] == '\\')) {
          ++i;
        }
        raw.push_back(input[i++]);
      }
      if (i < input.size() && input[i] == '"') {
        ++i;
      }
    } else {
      while (i < input.size() && !util::IsAsciiSpace(input[i])) {
        raw.push_back(input[i++]);
      }
    }
    if (raw.empty()) {
      continue;
    }
    if (quoted) {
      query.terms.push_back(
          {FilterTerm::Kind::Text, negated, util::FoldCaseUtf8(raw)});
      continue;
    }
    const std::string_view sv(raw);
    if (sv.front() == ':') {
      std::string_view tag = sv.substr(1);
      if (!tag.empty() && tag.back() == ':') {
        tag.remove_suffix(1);
      }
      if (!tag.empty()) {
        query.terms.push_back(
            {FilterTerm::Kind::Tag, negated, util::FoldCaseUtf8(tag)});
      }
    } else if (util::StartsWithIgnoreCaseAscii(sv, "s:")) {
      const std::string val = NormalizeStatusValue(sv.substr(2));
      if (!val.empty()) {
        query.terms.push_back({FilterTerm::Kind::Status, negated, val});
      }
    } else if (util::StartsWithIgnoreCaseAscii(sv, "status:")) {
      const std::string val = NormalizeStatusValue(sv.substr(7));
      if (!val.empty()) {
        query.terms.push_back({FilterTerm::Kind::Status, negated, val});
      }
    } else if (util::StartsWithIgnoreCaseAscii(sv, "r:")) {
      const std::string val = util::FoldCaseUtf8(sv.substr(2));
      if (!val.empty()) {
        query.terms.push_back({FilterTerm::Kind::Role, negated, val});
      }
    } else if (util::StartsWithIgnoreCaseAscii(sv, "role:")) {
      const std::string val = util::FoldCaseUtf8(sv.substr(5));
      if (!val.empty()) {
        query.terms.push_back({FilterTerm::Kind::Role, negated, val});
      }
    } else {
      query.terms.push_back(
          {FilterTerm::Kind::Text, negated, util::FoldCaseUtf8(sv)});
    }
  }
  return query;
}

SparseTreeResult EvaluateSparseTree(
    const OrgDocument& doc,
    const SparseQuery& query,
    const std::vector<std::string>& scope_root_ids) {
  SparseTreeResult result;
  if (query.Empty()) {
    return result;
  }

  const auto todo_keywords = CollectTodoKeywordSet(doc);

  auto eval_node = [&](const OrgNode& node) -> std::pair<bool, bool> {
    // Evaluate cheap metadata terms first before lazily folding text.
    for (const auto& term : query.terms) {
      if (term.kind == FilterTerm::Kind::Text) {
        continue;
      }
      bool hit = false;
      switch (term.kind) {
        case FilterTerm::Kind::Tag:
          hit = std::ranges::any_of(node.tags, [&](std::string_view tag) {
            return util::FoldCaseUtf8(tag) == term.value;
          });
          break;
        case FilterTerm::Kind::Status: {
          const std::string_view canonical = CanonicalNodeStatus(node.status);
          if (!canonical.empty() && canonical == term.value) {
            hit = true;
          } else if (const auto tool_st = GetProperty(node, "TOOL_STATUS");
                     tool_st && NormalizeStatusValue(*tool_st) == term.value) {
            hit = true;
          } else if (const auto kw =
                         ExtractTodoKeywordWithSet(node, todo_keywords);
                     !kw.empty() && util::FoldCaseUtf8(kw) == term.value) {
            hit = true;
          }
          break;
        }
        case FilterTerm::Kind::Role:
          hit = util::EqualsIgnoreCaseAscii(RoleFilterLabel(node.kind),
                                            term.value);
          break;
        case FilterTerm::Kind::Text:
          break;
      }
      if (term.negated ? hit : !hit) {
        return {false, false};
      }
    }

    bool text_loaded = false;
    std::string head_low;
    std::string body_low;
    bool matched_in_body = false;

    for (const auto& term : query.terms) {
      if (term.kind != FilterTerm::Kind::Text) {
        continue;
      }
      if (!text_loaded) {
        const std::string_view slice = doc.NodeRawSlice(node);
        const size_t nl = slice.find('\n');
        head_low = util::FoldCaseUtf8(
            nl == std::string_view::npos ? slice : slice.substr(0, nl));
        body_low = util::FoldCaseUtf8(GetNodeRawBody(doc, node.id));
        text_loaded = true;
      }
      const bool in_head = head_low.find(term.value) != std::string::npos;
      const bool in_body = body_low.find(term.value) != std::string::npos;
      const bool hit = in_head || in_body;
      if (term.negated ? hit : !hit) {
        return {false, false};
      }
      if (!term.negated && !in_head && in_body) {
        matched_in_body = true;
      }
    }
    return {true, matched_in_body};
  };

  std::unordered_set<std::string_view> visited;
  auto dfs = [&](this auto&& self, std::string_view id) -> bool {
    const auto* node = doc.Find(id);
    if (!node || !visited.insert(node->id).second) {
      return false;
    }
    const auto [matched, matched_in_body] = eval_node(*node);
    if (matched) {
      result.matched_ids.push_back(node->id);
      result.matched_set.insert(node->id);
    }
    bool has_matching_desc = false;
    for (const auto& cid : node->children) {
      if (self(cid)) {
        has_matching_desc = true;
      }
    }
    if (!matched && !has_matching_desc) {
      result.folded_ids.insert(node->id);
    } else if (matched && matched_in_body) {
      // Leave section and its own body visible.
    } else if (has_matching_desc) {
      result.body_folded_ids.insert(node->id);
    } else {
      result.folded_ids.insert(node->id);
    }
    return matched || has_matching_desc;
  };

  for (const auto& rid : scope_root_ids) {
    dfs(rid);
  }
  return result;
}

}  // namespace orgness::org
