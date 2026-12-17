#include "org/document.hpp"
#include "org/escape.hpp"
#include "org/internal.hpp"
#include "org/parser.hpp"
#include "util/reflect.hpp"
#include "util/text.hpp"

#include <ranges>

namespace orgness::org {

namespace {

// Plain aggregate reflected via Boost.PFR into Org :PROPERTIES: keys:
// STEP, TOOL_CALL_ID, TOOL_NAME, TOOL_STATUS, ARTIFACT, CHECKPOINT, COLLAPSED.
struct ToolNodeProps {
  int step = 0;
  std::string tool_call_id;
  std::string tool_name;
  std::string tool_status;
  std::string artifact;
  std::string checkpoint;
  bool collapsed = false;
};

void BuildToolNodePayload(int step_number,
                          const ToolNodeRecord& rec,
                          std::string& title_out,
                          std::vector<std::pair<std::string, std::string>>& props_out,
                          std::string& body_out) {
  title_out = detail::SanitizeSingleLine(rec.tool_name);
  if (const std::string sum = detail::SanitizeSingleLine(rec.summary);
      !sum.empty()) {
    title_out.push_back(' ');
    title_out += sum;
  }

  const ToolNodeProps prop_meta{
      .step = step_number,
      .tool_call_id = detail::SanitizeSingleLine(rec.tool_call_id),
      .tool_name = detail::SanitizeSingleLine(rec.tool_name),
      .tool_status = rec.is_error ? "error" : "ok",
      .artifact = detail::SanitizeSingleLine(rec.artifact_rel_path),
      .checkpoint = detail::SanitizeSingleLine(rec.checkpoint_id),
      .collapsed = rec.collapsed,
  };
  props_out = util::ToOrgProperties(prop_meta);

  body_out = "#+begin_src json :type tool_args\n";
  std::string esc_args = EscapeOrgExampleBody(
      rec.args_json.empty() ? std::string_view("{}")
                            : std::string_view(rec.args_json));
  while (!esc_args.empty() && esc_args.back() == '\n') {
    esc_args.pop_back();
  }
  body_out += esc_args;
  body_out += "\n#+end_src\n";

  const std::string res_lang = detail::SanitizeSingleLine(rec.result_lang);
  const std::string_view res_type =
      rec.truncated ? "tool_result_preview" : "tool_result";
  if (!res_lang.empty()) {
    body_out +=
        "#+begin_src " + res_lang + " :type " + std::string(res_type) + "\n";
  } else {
    body_out += "#+begin_example :type " + std::string(res_type) + "\n";
  }
  if (!rec.output.empty()) {
    std::string esc_out = EscapeOrgExampleBody(rec.output);
    while (!esc_out.empty() && esc_out.back() == '\n') {
      esc_out.pop_back();
    }
    body_out += esc_out;
    body_out.push_back('\n');
  }
  body_out += res_lang.empty() ? "#+end_example" : "#+end_src";
  if (!rec.artifact_rel_path.empty()) {
    body_out += "\nFull output: [[file:" +
                detail::SanitizeSingleLine(rec.artifact_rel_path) + "]]";
  }
}

std::string ReplaceHeadlineInSlice(std::string_view slice,
                                   const OrgNode& node) {
  std::string out = detail::FormatHeadlineLine(node);
  if (const size_t nl = slice.find('\n'); nl != std::string_view::npos) {
    out.append(slice.substr(nl));
  }
  return out;
}

}  // namespace

std::string AddStepNode(OrgDocument& doc,
                        std::string_view assistant_id,
                        int step_number,
                        std::string_view thinking,
                        std::string_view text) {
  const OrgNode* parent = doc.Find(assistant_id);
  if (!parent) {
    return {};
  }
  OrgNode node;
  node.id = GenerateNodeId(doc);
  node.level = parent->level + 1;
  node.kind = NodeKind::Step;
  node.title = std::to_string(step_number);
  node.thinking.assign(thinking);
  node.body.assign(text);
  node.parent_id = parent->id;
  node.properties.emplace_back("ID", node.id);

  const std::string raw = detail::FormatManagedNodeFull(node, thinking, text);
  const std::string id = node.id;
  doc.nodes.emplace(id, std::move(node));
  if (OrgNode* p = doc.Find(assistant_id)) {
    p->collapsed = false;
    p->children.push_back(id);
  }
  detail::RebuildRawSourceWithOverrides(doc, {{id, raw}});
  return id;
}

bool IsToolGroupNode(const OrgNode& node) {
  if (node.kind != NodeKind::Tool) {
    return false;
  }
  const auto flag = GetProperty(node, "TOOL_GROUP");
  return flag.has_value() && util::EqualsIgnoreCaseAscii(*flag, "t");
}

std::string EnsureToolGroupNode(OrgDocument& doc,
                                std::string_view assistant_id,
                                bool* created_out) {
  if (created_out) {
    *created_out = false;
  }
  const OrgNode* parent = doc.Find(assistant_id);
  if (!parent) {
    return {};
  }
  for (const auto& cid : parent->children) {
    if (const OrgNode* child = doc.Find(cid); child && IsToolGroupNode(*child)) {
      return child->id;
    }
  }
  const std::vector<std::pair<std::string, std::string>> props = {
      {"TOOL_GROUP", "t"},
      {"COLLAPSED", "t"},
  };
  const std::string id =
      AddChildNode(doc, assistant_id, NodeKind::Tool, "tools (0)", {}, props);
  if (OrgNode* created = doc.Find(id)) {
    created->collapsed = true;
    if (created_out) {
      *created_out = true;
    }
  }
  return id;
}

std::string AddToolNode(OrgDocument& doc,
                        std::string_view assistant_id,
                        int step_number,
                        const ToolNodeRecord& rec) {
  if (!doc.Find(assistant_id)) {
    return {};
  }
  std::string title;
  std::vector<std::pair<std::string, std::string>> props;
  std::string body;
  BuildToolNodePayload(step_number, rec, title, props, body);

  const std::string id =
      AddChildNode(doc, assistant_id, NodeKind::Tool, title, body, props);
  if (OrgNode* created = doc.Find(id)) {
    created->tool_args_json = rec.args_json.empty() ? "{}" : rec.args_json;
    created->body = rec.output;
    if (rec.collapsed) {
      created->collapsed = true;
    }
  }
  return id;
}

bool AppendToolNodesBatch(
    OrgDocument& doc,
    std::string_view assistant_id,
    const std::vector<std::pair<int, ToolNodeRecord>>& items,
    std::string* group_id_out,
    bool* created_group_out,
    std::vector<std::string>* added_tool_ids_out) {
  if (group_id_out) {
    group_id_out->clear();
  }
  if (created_group_out) {
    *created_group_out = false;
  }
  if (added_tool_ids_out) {
    added_tool_ids_out->clear();
  }
  if (items.empty()) {
    return false;
  }
  const OrgNode* assistant = doc.Find(assistant_id);
  if (!assistant) {
    return false;
  }
  const std::string assistant_id_str = assistant->id;
  const int assistant_level = assistant->level;

  std::string group_id;
  for (const auto& cid : assistant->children) {
    if (const OrgNode* child = doc.Find(cid); child && IsToolGroupNode(*child)) {
      group_id = child->id;
      break;
    }
  }

  std::unordered_map<std::string, std::string> overrides;
  overrides.reserve(items.size() + 1);
  bool created_group = false;
  int group_level = assistant_level + 1;

  if (group_id.empty()) {
    OrgNode grp;
    grp.id = GenerateNodeId(doc);
    grp.level = std::max(1, group_level);
    grp.kind = NodeKind::Tool;
    grp.title = "tools (0)";
    grp.parent_id = assistant_id_str;
    grp.collapsed = true;
    grp.properties = {
        {"ID", grp.id},
        {"TOOL_GROUP", "t"},
        {"COLLAPSED", "t"},
    };
    group_id = grp.id;
    doc.nodes.emplace(group_id, std::move(grp));
    if (OrgNode* par = doc.Find(assistant_id_str)) {
      par->collapsed = false;
      par->children.push_back(group_id);
    }
    created_group = true;
  } else if (const OrgNode* existing_grp = doc.Find(group_id)) {
    group_level = existing_grp->level;
  }

  if (added_tool_ids_out) {
    added_tool_ids_out->reserve(items.size());
  }
  for (const auto& [step_number, rec] : items) {
    std::string title;
    std::vector<std::pair<std::string, std::string>> extra_props;
    std::string body;
    BuildToolNodePayload(step_number, rec, title, extra_props, body);

    OrgNode node;
    node.id = GenerateNodeId(doc);
    node.level = std::max(1, group_level + 1);
    node.kind = NodeKind::Tool;
    node.title = std::move(title);
    node.parent_id = group_id;
    node.properties.reserve(extra_props.size() + 1);
    node.properties.emplace_back("ID", node.id);
    for (auto& kv : extra_props) {
      node.properties.push_back(std::move(kv));
    }
    std::string raw = detail::FormatNewNodeRaw(node, node.properties, body);
    node.tool_args_json = rec.args_json.empty() ? "{}" : rec.args_json;
    node.body = rec.output;
    node.collapsed = rec.collapsed;

    const std::string tid = node.id;
    doc.nodes.emplace(tid, std::move(node));
    if (OrgNode* grp = doc.Find(group_id)) {
      grp->children.push_back(tid);
    }
    overrides.emplace(tid, std::move(raw));
    if (added_tool_ids_out) {
      added_tool_ids_out->push_back(tid);
    }
  }

  if (OrgNode* grp = doc.Find(group_id)) {
    size_t count = 0;
    for (const auto& cid : grp->children) {
      if (const OrgNode* c = doc.Find(cid); c && c->kind == NodeKind::Tool) {
        ++count;
      }
    }
    grp->title = "tools (" + std::to_string(count) + ")";
    if (created_group) {
      overrides.emplace(group_id,
                        detail::FormatNewNodeRaw(*grp, grp->properties, {}));
    } else {
      overrides.emplace(group_id,
                        ReplaceHeadlineInSlice(doc.NodeRawSlice(*grp), *grp));
    }
  }

  detail::RebuildRawSourceWithOverrides(doc, overrides);
  if (group_id_out) {
    *group_id_out = group_id;
  }
  if (created_group_out) {
    *created_group_out = created_group;
  }
  return true;
}

bool ParseToolNodeBlocks(const OrgNode& node, ToolNodeRecord& out) {
  out = {};
  const auto meta = util::FromOrgProperties<ToolNodeProps>(node.properties);
  out.tool_call_id = meta.tool_call_id;
  out.tool_name = meta.tool_name;
  out.is_error = util::EqualsIgnoreCaseAscii(meta.tool_status, "error");
  out.artifact_rel_path = meta.artifact;
  out.checkpoint_id = meta.checkpoint;
  out.collapsed = meta.collapsed || node.collapsed;
  if (!node.tool_args_json.empty()) {
    out.args_json = node.tool_args_json;
    out.output = node.body;
    out.result_lang = node.tool_result_lang;
    out.truncated =
        node.tool_result_truncated || !out.artifact_rel_path.empty();
    return !out.tool_name.empty();
  }
  out.args_json = node.tool_args_json;

  enum class BlockMode { None, Args, ResultExample, ResultSrc };
  BlockMode mode = BlockMode::None;
  std::string args_buf;
  std::string result_buf;
  bool saw_args = false;
  bool saw_result = false;
  bool args_first_line = true;
  bool result_first_line = true;

  for (std::string_view line : util::SplitLinesView(node.body)) {
    const std::string_view trimmed = util::TrimAllWs(line);
    const std::string upper = util::ToUpperAscii(trimmed);
    if (mode == BlockMode::None) {
      if (upper.starts_with("#+BEGIN_SRC") &&
          upper.find(":TYPE TOOL_ARGS") != std::string::npos) {
        mode = BlockMode::Args;
        saw_args = true;
        args_buf.clear();
        args_first_line = true;
      } else if (upper.starts_with("#+BEGIN_SRC") &&
                 (upper.find(":TYPE TOOL_RESULT_PREVIEW") != std::string::npos ||
                  upper.find(":TYPE TOOL_RESULT") != std::string::npos)) {
        mode = BlockMode::ResultSrc;
        saw_result = true;
        if (upper.find(":TYPE TOOL_RESULT_PREVIEW") != std::string::npos) {
          out.truncated = true;
        }
        std::string_view rest = util::TrimAllWs(trimmed.substr(11));
        const size_t sp = rest.find_first_of(" \t");
        if (sp != std::string_view::npos && !rest.starts_with(':')) {
          out.result_lang = std::string(rest.substr(0, sp));
        }
        result_buf.clear();
        result_first_line = true;
      } else if (upper.starts_with("#+BEGIN_EXAMPLE") &&
                 upper.find(":TYPE TOOL_RESULT_PREVIEW") != std::string::npos) {
        mode = BlockMode::ResultExample;
        saw_result = true;
        out.truncated = true;
        result_buf.clear();
        result_first_line = true;
      } else if (upper.starts_with("#+BEGIN_EXAMPLE") &&
                 upper.find(":TYPE TOOL_RESULT") != std::string::npos) {
        mode = BlockMode::ResultExample;
        saw_result = true;
        result_buf.clear();
        result_first_line = true;
      }
    } else if (((mode == BlockMode::Args || mode == BlockMode::ResultSrc) &&
                upper.starts_with("#+END_SRC")) ||
               (mode == BlockMode::ResultExample &&
                upper.starts_with("#+END_EXAMPLE"))) {
      mode = BlockMode::None;
    } else {
      std::string& dst = (mode == BlockMode::Args) ? args_buf : result_buf;
      bool& is_first =
          (mode == BlockMode::Args) ? args_first_line : result_first_line;
      if (!is_first) {
        dst.push_back('\n');
      }
      is_first = false;
      dst += UnescapeOrgLine(line, /*block_mode=*/true);
    }
  }

  if (saw_args) {
    out.args_json = std::move(args_buf);
  }
  if (out.args_json.empty()) {
    out.args_json = "{}";
  }
  if (saw_result) {
    out.output = std::move(result_buf);
  } else {
    out.output = node.body;
    if (!out.artifact_rel_path.empty()) {
      out.truncated = true;
    }
  }
  return !out.tool_name.empty();
}

}  // namespace orgness::org
