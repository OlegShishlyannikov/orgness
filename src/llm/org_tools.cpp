#include "llm/tools.hpp"
#include "org/escape.hpp"
#include "org/schedule.hpp"
#include "org/sparse_filter.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace orgness::llm {

namespace {

size_t ClampUtf8Start(std::string_view s, size_t pos) {
  pos = std::min(pos, s.size());
  while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) {
    ++pos;
  }
  return pos;
}

size_t ClampUtf8End(std::string_view s, size_t pos) {
  pos = std::min(pos, s.size());
  while (pos > 0 && pos < s.size() &&
         (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) {
    --pos;
  }
  return pos;
}

std::string FormatHeaderSummary(const org::OrgNode& node) {
  std::string line = "[" + node.id + "] ";
  line.append(static_cast<size_t>(std::max(1, node.level)), '*');
  line.push_back(' ');
  const std::string_view kind = org::NodeKindLabel(node.kind);
  if (!kind.empty()) {
    line += kind;
    if (!node.title.empty()) {
      line.push_back(' ');
    }
  }
  line += node.title;
  if (!node.tags.empty()) {
    line += "  :";
    for (const auto& t : node.tags) {
      line += t;
      line.push_back(':');
    }
  }
  const std::string_view st = org::NodeStatusLabel(node.status);
  const auto merges = org::GetMergeParents(node);
  if (!st.empty() || !node.children.empty() || !merges.empty()) {
    line += "  (";
    bool need_sep = false;
    if (!st.empty()) {
      line += st;
      need_sep = true;
    }
    if (!node.children.empty()) {
      if (need_sep) line += ", ";
      line += std::to_string(node.children.size());
      line += (node.children.size() == 1 ? " child" : " children");
      need_sep = true;
    }
    if (!merges.empty()) {
      if (need_sep) line += ", ";
      line += "merge:";
      for (size_t i = 0; i < merges.size(); ++i) {
        if (i > 0) line.push_back(',');
        line += merges[i];
      }
    }
    line.push_back(')');
  }
  return line;
}

ToolOutput RunOrgOutline(const nlohmann::json& args, const ToolContext& ctx) {
  if (!ctx.doc) {
    return {"no session document loaded", true, ""};
  }
  const std::string root_id =
      (args.contains("root_id") && args["root_id"].is_string())
          ? args["root_id"].get<std::string>()
          : std::string{};
  const int max_depth = std::clamp(
      (args.contains("max_depth") && args["max_depth"].is_number_integer())
          ? args["max_depth"].get<int>()
          : 4,
      1, 32);
  const std::string query_str =
      (args.contains("query") && args["query"].is_string())
          ? args["query"].get<std::string>()
          : std::string{};
  const int max_nodes = std::clamp(
      (args.contains("max_nodes") && args["max_nodes"].is_number_integer())
          ? args["max_nodes"].get<int>()
          : 150,
      1, 500);

  std::vector<std::string> roots;
  if (!root_id.empty()) {
    if (!ctx.doc->Find(root_id)) {
      return {"node not found: " + root_id, true, root_id};
    }
    roots.push_back(root_id);
  } else {
    roots = ctx.doc->root_ids;
  }

  std::string summary;
  if (!root_id.empty()) summary = root_id;
  if (!query_str.empty()) {
    if (!summary.empty()) summary.push_back(' ');
    summary += query_str;
  }

  const org::SparseQuery query = org::ParseSparseQuery(query_str);
  std::ostringstream out;
  int emitted = 0;
  bool truncated = false;

  if (!query.Empty()) {
    const auto res = org::EvaluateSparseTree(*ctx.doc, query, roots);
    for (const auto& mid : res.matched_ids) {
      if (emitted >= max_nodes) {
        truncated = true;
        break;
      }
      if (const org::OrgNode* n = ctx.doc->Find(mid)) {
        out << FormatHeaderSummary(*n) << '\n';
        ++emitted;
      }
    }
    if (emitted == 0) {
      return {"no matching nodes for query: " + query_str, false, summary};
    }
    if (truncated) {
      out << "... truncated at " << max_nodes << " of "
          << res.matched_ids.size() << " matches\n";
    }
    return {out.str(), false, summary};
  }

  std::unordered_set<std::string> visited;
  std::function<void(const std::string&, int)> dfs = [&](const std::string& id,
                                                         int depth) {
    if (truncated || depth >= max_depth || !visited.insert(id).second) {
      return;
    }
    const org::OrgNode* n = ctx.doc->Find(id);
    if (!n) {
      return;
    }
    if (emitted >= max_nodes) {
      truncated = true;
      return;
    }
    for (int i = 0; i < depth; ++i) {
      out << "  ";
    }
    out << FormatHeaderSummary(*n) << '\n';
    ++emitted;
    for (const auto& cid : n->children) {
      dfs(cid, depth + 1);
      if (truncated) {
        return;
      }
    }
  };
  for (const auto& rid : roots) {
    dfs(rid, 0);
  }
  if (truncated) {
    out << "... truncated at " << max_nodes
        << " nodes (narrow with root_id, max_depth, or query)\n";
  }
  return {emitted == 0 ? std::string("(empty document)") : out.str(), false,
          summary};
}

ToolOutput RunOrgReadNode(const nlohmann::json& args, const ToolContext& ctx) {
  if (!ctx.doc) {
    return {"no session document loaded", true, ""};
  }
  if (!args.contains("id") || !args["id"].is_string() ||
      args["id"].get<std::string>().empty()) {
    return {"missing required string argument: id", true, ""};
  }
  const std::string id = args["id"].get<std::string>();
  const org::OrgNode* node = ctx.doc->Find(id);
  if (!node) {
    return {"node not found: " + id, true, id};
  }
  const bool include_thinking =
      args.contains("include_thinking") && args["include_thinking"].is_boolean()
          ? args["include_thinking"].get<bool>()
          : false;
  const bool include_children =
      args.contains("include_children") && args["include_children"].is_boolean()
          ? args["include_children"].get<bool>()
          : true;
  const int raw_offset =
      (args.contains("offset") && args["offset"].is_number_integer())
          ? args["offset"].get<int>()
          : 0;
  const size_t offset = static_cast<size_t>(std::max(0, raw_offset));
  const size_t limit = static_cast<size_t>(std::clamp(
      (args.contains("limit") && args["limit"].is_number_integer())
          ? args["limit"].get<int>()
          : 8192,
      1, 32768));

  std::ostringstream out;
  out << FormatHeaderSummary(*node) << '\n';
  if (!node->parent_id.empty()) {
    out << "parent_id: " << node->parent_id << '\n';
  }
  const std::string ctx_parent = org::ContextParentId(*ctx.doc, node->id);
  if (!ctx_parent.empty() && ctx_parent != node->parent_id) {
    out << "context_parent_id: " << ctx_parent << '\n';
  }
  if (const auto model = org::GetProperty(*node, "MODEL")) {
    out << "model: " << *model << '\n';
  }
  if (const auto art = org::GetProperty(*node, "ARTIFACT")) {
    out << "artifact: " << *art << '\n';
  }
  if (include_thinking && !node->thinking.empty()) {
    out << "\n--- thinking ---\n" << node->thinking << "\n--- end thinking ---\n";
  }

  const std::string_view body = node->body;
  const size_t total = body.size();
  const size_t slice_start = ClampUtf8Start(body, offset);
  const size_t slice_end =
      ClampUtf8End(body, slice_start + std::min(limit, total - slice_start));
  out << "\n--- body (" << slice_start << ".." << slice_end << " of " << total
      << " bytes) ---\n";
  if (slice_end > slice_start) {
    out << body.substr(slice_start, slice_end - slice_start) << '\n';
  }
  if (slice_end < total) {
    out << "... remaining_bytes: " << (total - slice_end)
        << " (call org_read_node with offset=" << slice_end << ")\n";
  }

  if (include_children && !node->children.empty()) {
    out << "\n--- children (" << node->children.size() << ") ---\n";
    for (const auto& cid : node->children) {
      if (const org::OrgNode* child = ctx.doc->Find(cid)) {
        out << FormatHeaderSummary(*child) << '\n';
      }
    }
  }
  return {out.str(), false, id};
}

ToolOutput RunOrgGetBranch(const nlohmann::json& args, const ToolContext& ctx) {
  if (!ctx.doc) {
    return {"no session document loaded", true, ""};
  }
  if (!args.contains("id") || !args["id"].is_string() ||
      args["id"].get<std::string>().empty()) {
    return {"missing required string argument: id", true, ""};
  }
  const std::string id = args["id"].get<std::string>();
  const org::OrgNode* cur = ctx.doc->Find(id);
  if (!cur) {
    return {"node not found: " + id, true, id};
  }
  const std::string mode =
      (args.contains("mode") && args["mode"].is_string())
          ? args["mode"].get<std::string>()
          : std::string("summary");
  if (mode != "summary" && mode != "full") {
    return {"invalid mode (expected \"summary\" or \"full\")", true, id};
  }
  const bool full = (mode == "full");
  const size_t max_chars = static_cast<size_t>(std::clamp(
      (args.contains("max_chars") && args["max_chars"].is_number_integer())
          ? args["max_chars"].get<int>()
          : 12000,
      512, 48000));

  std::vector<const org::OrgNode*> chain;
  std::unordered_set<std::string> seen;
  while (cur && seen.insert(cur->id).second) {
    chain.push_back(cur);
    const std::string ctx_parent = org::ContextParentId(*ctx.doc, cur->id);
    cur = ctx_parent.empty() ? nullptr : ctx.doc->Find(ctx_parent);
  }
  std::reverse(chain.begin(), chain.end());

  std::string out;
  for (const org::OrgNode* n : chain) {
    if (org::HasTag(*n, "noexport")) {
      continue;
    }
    std::string entry = FormatHeaderSummary(*n) + "\n";
    if (!n->body.empty()) {
      constexpr size_t kSummaryExcerptBytes = 400;
      const size_t cap = full ? n->body.size() : kSummaryExcerptBytes;
      const size_t end = ClampUtf8End(n->body, std::min(n->body.size(), cap));
      entry.append(n->body.data(), end);
      if (end < n->body.size()) {
        entry += "... [truncated; use org_read_node id=" + n->id + "]";
      }
      entry.push_back('\n');
    }
    entry.push_back('\n');
    if (out.size() + entry.size() > max_chars) {
      const size_t room = (max_chars > out.size()) ? (max_chars - out.size()) : 0;
      const size_t cut = ClampUtf8End(entry, room);
      out.append(entry.data(), cut);
      out += "\n... branch truncated at " + std::to_string(max_chars) +
             " bytes (inspect individual nodes with org_read_node)\n";
      break;
    }
    out += entry;
  }
  return {out.empty() ? std::string("(empty branch)") : out, false,
          id + " (" + mode + ")"};
}

ToolOutput RunAskQuestion(const nlohmann::json& args, const ToolContext& ctx) {
  if (!args.contains("question") || !args["question"].is_string() ||
      args["question"].get_ref<const std::string&>().empty()) {
    return {"missing required non-empty parameter: question", true,
            "ask_question", "", false};
  }
  if (!ctx.ask_question) {
    return {"interactive ask_question is unavailable in this environment", true,
            "ask_question", "", false};
  }
  QuestionRequest req;
  req.question = args["question"].get<std::string>();
  if (args.contains("options") && args["options"].is_array()) {
    for (const auto& opt : args["options"]) {
      if (opt.is_string() && !opt.get_ref<const std::string&>().empty()) {
        req.options.push_back(opt.get<std::string>());
      }
    }
  }
  req.multi_select = args.contains("multi_select") &&
                     args["multi_select"].is_boolean() &&
                     args["multi_select"].get<bool>();
  const QuestionAnswer ans = ctx.ask_question(req);
  if (ans.cancelled) {
    return {"user cancelled question", true, req.question, "", true};
  }
  std::ostringstream out;
  if (!ans.selected_options.empty()) {
    out << "selected: ";
    for (size_t i = 0; i < ans.selected_options.size(); ++i) {
      if (i > 0) out << ", ";
      out << ans.selected_options[i];
    }
    out << "\n";
  }
  if (!ans.custom_text.empty()) {
    out << "answer: " << ans.custom_text << "\n";
  }
  const std::string text = out.str();
  return {text.empty() ? std::string("(empty answer)") : text, false,
          req.question, "", true};
}

ToolOutput RunOrgSchedule(const nlohmann::json& args, const ToolContext& ctx) {
  if (!ctx.apply_org_mutation) {
    return {"org mutation bridge is unavailable", true, "org_schedule", "",
            true};
  }
  OrgMutationRequest req;
  req.kind = OrgMutationKind::Schedule;
  req.node_id = args.value("node_id", std::string{});
  if (req.node_id.empty()) {
    req.node_id = ctx.current_node_id;
  }
  if (args.contains("scheduled") && args["scheduled"].is_string()) {
    req.scheduled = args["scheduled"].get<std::string>();
  }
  if (args.contains("deadline") && args["deadline"].is_string()) {
    req.deadline = args["deadline"].get<std::string>();
  }
  if (req.scheduled.empty() && req.deadline.empty()) {
    return {"provide at least one of 'scheduled' or 'deadline' (or \"clear\")",
            true, req.node_id, "", true};
  }
  return ctx.apply_org_mutation(req);
}

ToolOutput RunOrgAddTodo(const nlohmann::json& args, const ToolContext& ctx) {
  if (!ctx.apply_org_mutation) {
    return {"org mutation bridge is unavailable", true, "org_add_todo", "",
            true};
  }
  if (!args.contains("title") || !args["title"].is_string() ||
      args["title"].get_ref<const std::string&>().empty()) {
    return {"missing required non-empty parameter: title", true, "org_add_todo",
            "", true};
  }
  OrgMutationRequest req;
  req.kind = OrgMutationKind::AddTodo;
  req.parent_id = args.value("parent_id", std::string{});
  req.title = args["title"].get<std::string>();
  req.body = args.value("body", std::string{});
  req.scheduled = args.value("scheduled", std::string{});
  req.deadline = args.value("deadline", std::string{});
  return ctx.apply_org_mutation(req);
}

ToolOutput RunOrgSetStatus(const nlohmann::json& args, const ToolContext& ctx) {
  if (!ctx.apply_org_mutation) {
    return {"org mutation bridge is unavailable", true, "org_set_status", "",
            true};
  }
  OrgMutationRequest req;
  req.kind = OrgMutationKind::SetStatus;
  req.node_id = args.value("node_id", std::string{});
  if (req.node_id.empty()) {
    return {"missing required non-empty parameter: node_id", true,
            "org_set_status", "", true};
  }
  if (!args.contains("keyword") || !args["keyword"].is_string()) {
    return {"missing required string parameter: keyword (TODO, DONE, or \"\")",
            true, req.node_id, "", true};
  }
  req.keyword = args["keyword"].get<std::string>();
  return ctx.apply_org_mutation(req);
}

}  // namespace

ToolOutput ApplyOrgMutation(org::OrgDocument& doc,
                            const OrgMutationRequest& req) {
  const auto now = std::chrono::system_clock::now();
  auto parse_ts = [&](std::string_view text,
                      bool& is_clear,
                      std::optional<org::OrgTimestamp>& out_ts,
                      std::string& err) -> bool {
    is_clear = false;
    out_ts.reset();
    if (text.empty()) {
      return true;
    }
    if (util::EqualsIgnoreCaseAscii(text, "clear") ||
        util::EqualsIgnoreCaseAscii(text, "none")) {
      is_clear = true;
      return true;
    }
    if (const auto ts = org::ParseOrgTimestamp(text)) {
      out_ts = *ts;
      return true;
    }
    if (const auto ts = org::ParseUserScheduleInput(text, now)) {
      out_ts = *ts;
      return true;
    }
    err = "invalid timestamp: " + std::string(text);
    return false;
  };

  switch (req.kind) {
    case OrgMutationKind::Schedule: {
      if (!doc.Find(req.node_id)) {
        return {"node not found: " + req.node_id, true, req.node_id, "", true};
      }
      bool clear_s = false;
      bool clear_d = false;
      std::optional<org::OrgTimestamp> ts_s;
      std::optional<org::OrgTimestamp> ts_d;
      std::string err;
      if (!parse_ts(req.scheduled, clear_s, ts_s, err) ||
          !parse_ts(req.deadline, clear_d, ts_d, err)) {
        return {err, true, req.node_id, "", true};
      }
      std::ostringstream res;
      if (clear_s) {
        if (!org::SetNodeScheduled(doc, req.node_id, std::nullopt)) {
          return {"failed to clear SCHEDULED on " + req.node_id, true,
                  req.node_id, "", true};
        }
        res << "cleared SCHEDULED on " << req.node_id << "\n";
      } else if (ts_s.has_value()) {
        if (!org::SetNodeScheduled(doc, req.node_id, ts_s)) {
          return {"failed to set SCHEDULED on " + req.node_id, true,
                  req.node_id, "", true};
        }
        res << "set SCHEDULED=" << org::FormatOrgTimestamp(*ts_s) << " on "
            << req.node_id << "\n";
      }
      if (clear_d) {
        if (!org::SetNodeDeadline(doc, req.node_id, std::nullopt)) {
          return {"failed to clear DEADLINE on " + req.node_id, true,
                  req.node_id, "", true};
        }
        res << "cleared DEADLINE on " << req.node_id << "\n";
      } else if (ts_d.has_value()) {
        if (!org::SetNodeDeadline(doc, req.node_id, ts_d)) {
          return {"failed to set DEADLINE on " + req.node_id, true, req.node_id,
                  "", true};
        }
        res << "set DEADLINE=" << org::FormatOrgTimestamp(*ts_d) << " on "
            << req.node_id << "\n";
      }
      return {res.str(), false, req.node_id, "", true};
    }
    case OrgMutationKind::AddTodo: {
      bool clear_s = false;
      bool clear_d = false;
      std::optional<org::OrgTimestamp> ts_s;
      std::optional<org::OrgTimestamp> ts_d;
      std::string err;
      if (!parse_ts(req.scheduled, clear_s, ts_s, err) ||
          !parse_ts(req.deadline, clear_d, ts_d, err)) {
        return {err, true, req.title, "", true};
      }
      const org::OrgNode* parent = nullptr;
      if (!req.parent_id.empty()) {
        parent = doc.Find(req.parent_id);
        if (!parent) {
          return {"parent node not found: " + req.parent_id, true, req.title,
                  "", true};
        }
      }
      std::string full_title = req.title;
      if (!full_title.starts_with("TODO ") && !full_title.starts_with("DONE ")) {
        full_title = "TODO " + full_title;
      }
      const int new_level = parent ? parent->level + 1 : 1;
      const std::string safe_body =
          req.body.empty() ? std::string{}
                           : org::NestOrgBodyHeadings(req.body, new_level);
      const std::string new_id = org::AddChildNode(
          doc, req.parent_id, org::NodeKind::Raw, full_title, safe_body);
      if (new_id.empty()) {
        return {"failed to create TODO node", true, req.title, "", true};
      }
      org::MaterializeNodeSubheadings(doc, new_id);
      if (ts_s.has_value()) {
        (void)org::SetNodeScheduled(doc, new_id, ts_s);
      }
      if (ts_d.has_value()) {
        (void)org::SetNodeDeadline(doc, new_id, ts_d);
      }
      return {"created TODO node [" + new_id + "] " + full_title + "\n", false,
              new_id, "", true};
    }
    case OrgMutationKind::SetStatus: {
      if (!doc.Find(req.node_id)) {
        return {"node not found: " + req.node_id, true, req.node_id, "", true};
      }
      if (!org::SetNodeTodoKeyword(doc, req.node_id, req.keyword)) {
        return {"failed to update TODO keyword on " + req.node_id, true,
                req.node_id, "", true};
      }
      return {"updated node [" + req.node_id + "] keyword to '" + req.keyword +
                  "'\n",
              false, req.node_id, "", true};
    }
  }
  return {"unsupported org mutation", true, "org_mutation", "", true};
}

void RegisterInteractiveAndOrgMutationTools(ToolRegistry& registry) {
  registry.Register(
      ToolSpec{
          .name = "ask_question",
          .description =
              "Ask the user a structured question in a TUI modal with optional "
              "choices (single or multi-select) plus free-form 'Other' text.",
          .input_schema =
              {
                  {"type", "object"},
                  {"required", nlohmann::json::array({"question"})},
                  {"properties",
                   {
                       {"question", {{"type", "string"}}},
                       {"options",
                        {{"type", "array"},
                         {"items", {{"type", "string"}}}}},
                       {"multi_select", {{"type", "boolean"}}},
                   }},
              },
          .requires_approval = false,
      },
      RunAskQuestion);

  registry.Register(
      ToolSpec{
          .name = "org_schedule",
          .description =
              "Set or clear SCHEDULED and/or DEADLINE timestamps on an existing "
              "Org node (use Org timestamp, '+2h', '2026-12-15 10:00', or "
              "'clear').",
          .input_schema =
              {
                  {"type", "object"},
                  {"properties",
                   {
                       {"node_id", {{"type", "string"}}},
                       {"scheduled", {{"type", "string"}}},
                       {"deadline", {{"type", "string"}}},
                   }},
              },
          .requires_approval = true,
      },
      RunOrgSchedule);

  registry.Register(
      ToolSpec{
          .name = "org_add_todo",
          .description =
              "Create a new TODO Org heading (optionally under parent_id, with "
              "optional body, scheduled, and deadline).",
          .input_schema =
              {
                  {"type", "object"},
                  {"required", nlohmann::json::array({"title"})},
                  {"properties",
                   {
                       {"parent_id", {{"type", "string"}}},
                       {"title", {{"type", "string"}}},
                       {"body", {{"type", "string"}}},
                       {"scheduled", {{"type", "string"}}},
                       {"deadline", {{"type", "string"}}},
                   }},
              },
          .requires_approval = true,
      },
      RunOrgAddTodo);

  registry.Register(
      ToolSpec{
          .name = "org_set_status",
          .description =
              "Set or clear the TODO/DONE keyword on an existing Org node "
              "(keyword: 'TODO', 'DONE', or '' to clear).",
          .input_schema =
              {
                  {"type", "object"},
                  {"required", nlohmann::json::array({"node_id", "keyword"})},
                  {"properties",
                   {
                       {"node_id", {{"type", "string"}}},
                       {"keyword", {{"type", "string"}}},
                   }},
              },
          .requires_approval = true,
      },
      RunOrgSetStatus);
}

void RegisterReadOnlyOrgTools(ToolRegistry& registry) {
  registry.Register(
      ToolSpec{
          .name = "org_outline",
          .description =
              "Return a compact indented heading outline of the current .org "
              "session (IDs, roles, titles, tags, status, child counts; no "
              "bodies or thinking). Optionally filter with root_id, max_depth, "
              "or sparse query syntax (:tag, s:status, r:role, words, -neg).",
          .input_schema =
              {
                  {"type", "object"},
                  {"properties",
                   {
                       {"root_id", {{"type", "string"}}},
                       {"max_depth", {{"type", "integer"}, {"minimum", 1}}},
                       {"query", {{"type", "string"}}},
                       {"max_nodes", {{"type", "integer"}, {"minimum", 1}}},
                   }},
              },
      },
      RunOrgOutline);

  registry.Register(
      ToolSpec{
          .name = "org_read_node",
          .description =
              "Read metadata, UTF-8 byte-sliced body text, optional :THINKING: "
              "drawer, and direct child summaries for a specific .org node ID.",
          .input_schema =
              {
                  {"type", "object"},
                  {"required", nlohmann::json::array({"id"})},
                  {"properties",
                   {
                       {"id", {{"type", "string"}}},
                       {"include_thinking", {{"type", "boolean"}}},
                       {"include_children", {{"type", "boolean"}}},
                       {"offset", {{"type", "integer"}, {"minimum", 0}}},
                       {"limit", {{"type", "integer"}, {"minimum", 1}}},
                   }},
              },
      },
      RunOrgReadNode);

  registry.Register(
      ToolSpec{
          .name = "org_get_branch",
          .description =
              "Read the ancestor branch leading to a given .org node ID, "
              "skipping :noexport: nodes and noting any :MERGE_FROM: edges.",
          .input_schema =
              {
                  {"type", "object"},
                  {"required", nlohmann::json::array({"id"})},
                  {"properties",
                   {
                       {"id", {{"type", "string"}}},
                       {"mode",
                        {{"type", "string"},
                         {"enum", nlohmann::json::array({"summary", "full"})}}},
                       {"max_chars", {{"type", "integer"}, {"minimum", 512}}},
                   }},
              },
      },
      RunOrgGetBranch);
}

}  // namespace orgness::llm
