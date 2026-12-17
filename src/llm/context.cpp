#include "llm/context.hpp"
#include "llm/policy.hpp"
#include "org/schedule.hpp"
#include "util/atomic_fs.hpp"
#include "util/codec.hpp"
#include "util/file_kind.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <ranges>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace orgness::llm {

namespace {

constexpr size_t kMaxImageBytes = 10 * 1024 * 1024;
constexpr size_t kMaxImagesPerMessage = 4;

bool IsSupportedVisionMime(std::string_view mime) {
  return mime == "image/png" || mime == "image/jpeg" || mime == "image/webp" ||
         mime == "image/gif";
}

bool IsExcluded(const org::OrgNode& node) {
  return org::HasTag(node, "noexport");
}

void AppendRawSubtree(const org::OrgDocument& doc,
                      std::string_view id,
                      std::string& out,
                      std::unordered_set<std::string>& visited) {
  if (!visited.insert(std::string(id)).second) {
    return;
  }
  const org::OrgNode* node = doc.Find(id);
  if (!node || node->kind != org::NodeKind::Raw || IsExcluded(*node)) {
    return;
  }
  if (!out.empty()) {
    out += "\n\n";
  }
  out.append(static_cast<size_t>(std::max(1, node->level)), '*');
  if (!node->title.empty()) {
    out.push_back(' ');
    out += node->title;
  }
  if (!node->body.empty()) {
    out.push_back('\n');
    out += node->body;
  }
  for (const auto& cid : node->children) {
    AppendRawSubtree(doc, cid, out, visited);
  }
}

bool TitleDuplicatesBodyLead(std::string_view title, std::string_view body) {
  if (title.empty() || body.empty()) {
    return false;
  }
  size_t pos = 0;
  while (pos < body.size()) {
    const size_t nl = body.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? body.size() : nl;
    std::string_view line = body.substr(pos, end - pos);
    while (!line.empty() &&
           (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) {
      line.remove_prefix(1);
    }
    while (!line.empty() &&
           (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
      line.remove_suffix(1);
    }
    if (!line.empty()) {
      constexpr std::string_view kEllipsis = "\xE2\x80\xA6";
      if (title.ends_with(kEllipsis)) {
        const std::string_view prefix =
            title.substr(0, title.size() - kEllipsis.size());
        return !prefix.empty() && line.starts_with(prefix);
      }
      return line == title;
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return false;
}

std::string_view StripLeadingPlanningLines(std::string_view body) {
  size_t pos = 0;
  bool stripped = false;
  while (pos < body.size()) {
    const size_t nl = body.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? body.size() : nl;
    std::string_view line = body.substr(pos, end - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (!org::IsPlanningLineText(line)) {
      break;
    }
    stripped = true;
    pos = (nl == std::string_view::npos) ? body.size() : (nl + 1);
  }
  if (stripped) {
    while (pos < body.size() && (body[pos] == '\n' || body[pos] == '\r')) {
      ++pos;
    }
  }
  return body.substr(pos);
}

std::string RenderNodeWithRawChildren(const org::OrgDocument& doc,
                                      const org::OrgNode& node) {
  const std::string_view clean_body = StripLeadingPlanningLines(node.body);
  std::string out =
      TitleDuplicatesBodyLead(node.title, clean_body) ? std::string{} : node.title;
  if (!clean_body.empty()) {
    if (!out.empty()) {
      out.push_back('\n');
    }
    out.append(clean_body);
  }
  std::unordered_set<std::string> visited;
  visited.insert(node.id);
  for (const auto& cid : node.children) {
    const org::OrgNode* child = doc.Find(cid);
    if (child && child->kind == org::NodeKind::Raw && !IsExcluded(*child) &&
        (node.kind == org::NodeKind::User || org::IsPureRawSubtree(doc, cid))) {
      AppendRawSubtree(doc, cid, out, visited);
    }
  }
  return out;
}

std::string RenderAssistantBodyWithRawChildren(const org::OrgDocument& doc,
                                               const org::OrgNode& node) {
  std::string out = node.body;
  std::unordered_set<std::string> visited;
  visited.insert(node.id);
  for (const auto& cid : node.children) {
    const org::OrgNode* child = doc.Find(cid);
    // Raw subheadings under ASSISTANT are part of the assistant's own prose;
    // AppendRawSubtree stops recursion at non-Raw dialogue branches nested
    // underneath them.
    if (child && child->kind == org::NodeKind::Raw && !IsExcluded(*child)) {
      AppendRawSubtree(doc, cid, out, visited);
    }
  }
  return out;
}

void ExtractImageAttachments(std::string_view text,
                             const std::filesystem::path& session_dir,
                             const std::filesystem::path& fallback_dir,
                             std::vector<ImageAttachment>& out) {
  if (out.size() >= kMaxImagesPerMessage) {
    return;
  }
  bool in_block = false;
  std::unordered_set<std::string> seen_paths;
  size_t pos = 0;
  while (pos < text.size() && out.size() < kMaxImagesPerMessage) {
    const size_t nl = text.find('\n', pos);
    const std::string_view line =
        (nl == std::string_view::npos) ? text.substr(pos)
                                       : text.substr(pos, nl - pos);
    std::string_view trimmed = line;
    while (!trimmed.empty() &&
           (trimmed.front() == ' ' || trimmed.front() == '\t')) {
      trimmed.remove_prefix(1);
    }
    const std::string up = util::ToUpperAscii(trimmed);
    if (up.starts_with("#+BEGIN_")) {
      in_block = true;
    } else if (up.starts_with("#+END_")) {
      in_block = false;
    } else if (!in_block) {
      size_t i = 0;
      while (i + 7 < line.size() && out.size() < kMaxImagesPerMessage) {
        if (line[i] == '~' || line[i] == '=' || line[i] == '`') {
          const size_t close = line.find(line[i], i + 1);
          if (close != std::string_view::npos) {
            i = close + 1;
            continue;
          }
        }
        if (line[i] == '[' && line[i + 1] == '[') {
          const size_t close = line.find("]]", i + 2);
          if (close != std::string_view::npos) {
            std::string_view inner = line.substr(i + 2, close - (i + 2));
            if (const size_t split = inner.find("][");
                split != std::string_view::npos) {
              inner = inner.substr(0, split);
            }
            if (inner.starts_with("file:")) {
              const auto probe =
                  util::ProbeFileLink(inner, session_dir, fallback_dir);
              if (probe.kind == util::FileKind::Image &&
                  IsSupportedVisionMime(probe.mime)) {
                // Confine image attachments to session_dir / fallback_dir and
                // block sensitive credential paths so untrusted links cannot
                // exfiltrate local files outside the workspace.
                bool allowed = !PolicyEngine::IsHardDeniedPath(probe.path);
                if (allowed && (!session_dir.empty() || !fallback_dir.empty())) {
                  const bool in_session =
                      !session_dir.empty() &&
                      util::ResolveWithinWorkspace(session_dir,
                                                   probe.path.string())
                          .has_value();
                  const bool in_fallback =
                      !fallback_dir.empty() &&
                      util::ResolveWithinWorkspace(fallback_dir,
                                                   probe.path.string())
                          .has_value();
                  allowed = in_session || in_fallback;
                }
                if (allowed) {
                  const std::string key = probe.path.string();
                  std::error_code ec;
                  const auto fsz = std::filesystem::file_size(probe.path, ec);
                  if (!ec && fsz > 0 && fsz <= kMaxImageBytes &&
                      seen_paths.insert(key).second) {
                    if (auto bytes = util::ReadFileAll(probe.path);
                        bytes && !bytes->empty() &&
                        bytes->size() <= kMaxImageBytes) {
                      const std::string mime = util::DetectMimeFromBytes(*bytes);
                      if (IsSupportedVisionMime(mime)) {
                        out.push_back({mime, util::Base64Encode(*bytes)});
                      }
                    }
                  }
                }
              }
            }
            i = close + 2;
            continue;
          }
        }
        ++i;
      }
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
}

void PushMessage(std::vector<Message>& messages, Message msg) {
  if (msg.role == Role::User && msg.tool_call_id.empty() &&
      !messages.empty() && messages.back().role == Role::User &&
      messages.back().tool_call_id.empty()) {
    if (!msg.text.empty()) {
      if (!messages.back().text.empty()) {
        messages.back().text += "\n\n";
      }
      messages.back().text += msg.text;
    }
    for (auto& img : msg.images) {
      if (messages.back().images.size() < kMaxImagesPerMessage) {
        messages.back().images.push_back(std::move(img));
      }
    }
    return;
  }
  messages.push_back(std::move(msg));
}

void AppendAssistantMessages(const org::OrgDocument& doc,
                             const org::OrgNode& node,
                             std::vector<Message>& out) {
  if (IsExcluded(node) || node.status == org::NodeStatus::Running ||
      node.status == org::NodeStatus::Error) {
    return;
  }
  struct StepGroup {
    std::string text;
    std::vector<org::ToolNodeRecord> tools;
  };
  std::map<int, StepGroup> steps;
  int fallback_step = 0;
  auto collect_tool = [&](const org::OrgNode& tool_node) {
    org::ToolNodeRecord rec;
    if (!org::ParseToolNodeBlocks(tool_node, rec)) {
      return;
    }
    int key = fallback_step > 0 ? fallback_step : 1;
    if (const auto sp = org::GetProperty(tool_node, "STEP")) {
      const int parsed = std::atoi(std::string(*sp).c_str());
      if (parsed > 0) {
        key = parsed;
      }
    }
    fallback_step = std::max(fallback_step, key);
    if (rec.tool_call_id.empty()) {
      rec.tool_call_id = tool_node.id;
    }
    steps[key].tools.push_back(std::move(rec));
  };
  for (const auto& cid : node.children) {
    const org::OrgNode* child = doc.Find(cid);
    if (!child || IsExcluded(*child)) {
      continue;
    }
    if (child->kind == org::NodeKind::Step) {
      const int num = std::atoi(child->title.c_str());
      const int key = (num > 0) ? num : ++fallback_step;
      fallback_step = std::max(fallback_step, key);
      if (!child->body.empty()) {
        if (!steps[key].text.empty()) {
          steps[key].text.push_back('\n');
        }
        steps[key].text += child->body;
      }
    } else if (org::IsToolGroupNode(*child)) {
      for (const auto& gcid : child->children) {
        const org::OrgNode* gc = doc.Find(gcid);
        if (gc && gc->kind == org::NodeKind::Tool && !IsExcluded(*gc)) {
          collect_tool(*gc);
        }
      }
    } else if (child->kind == org::NodeKind::Tool) {
      collect_tool(*child);
    }
  }

  for (auto& [step_num, grp] : steps) {
    (void)step_num;
    if (grp.tools.empty()) {
      if (!grp.text.empty()) {
        Message am;
        am.role = Role::Assistant;
        am.text = std::move(grp.text);
        PushMessage(out, std::move(am));
      }
      continue;
    }
    Message am;
    am.role = Role::Assistant;
    am.text = std::move(grp.text);
    for (const auto& t : grp.tools) {
      am.tool_calls.push_back({t.tool_call_id, t.tool_name, t.args_json});
    }
    PushMessage(out, std::move(am));
    for (const auto& t : grp.tools) {
      Message tm;
      tm.role = Role::Tool;
      tm.tool_call_id = t.tool_call_id;
      tm.tool_name = t.tool_name;
      tm.is_tool_error = t.is_error;
      tm.text = t.output;
      if (t.truncated && !t.artifact_rel_path.empty() &&
          tm.text.find(t.artifact_rel_path) == std::string::npos) {
        tm.text += "\n[output truncated; full artifact saved at " +
                   t.artifact_rel_path + "]";
      }
      PushMessage(out, std::move(tm));
    }
  }

  if (node.status != org::NodeStatus::Error) {
    const std::string rendered_body =
        RenderAssistantBodyWithRawChildren(doc, node);
    if (!rendered_body.empty()) {
      Message final_msg;
      final_msg.role = Role::Assistant;
      final_msg.text = rendered_body;
      PushMessage(out, std::move(final_msg));
    }
  }
}

std::vector<std::string> EffectiveParents(const org::OrgDocument& doc,
                                          const org::OrgNode& node) {
  std::vector<std::string> parents;
  std::unordered_set<std::string> seen;
  const std::string ctx_parent = org::ContextParentId(doc, node.id);
  if (!ctx_parent.empty() && doc.Find(ctx_parent) &&
      seen.insert(ctx_parent).second) {
    parents.push_back(ctx_parent);
  }
  for (const auto& mp : org::GetMergeParents(node)) {
    if (doc.Find(mp) && seen.insert(mp).second) {
      parents.push_back(mp);
    }
  }
  return parents;
}

std::string EscapeAttr(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    if (c == '"') {
      out += "&quot;";
    } else if (c == '\r' || c == '\n') {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string FormatBranchNodeSnippet(const org::OrgDocument& doc,
                                    const org::OrgNode& node) {
  if (node.kind == org::NodeKind::User || node.kind == org::NodeKind::Merge) {
    return "[USER] " + RenderNodeWithRawChildren(doc, node);
  }
  if (node.kind == org::NodeKind::Assistant) {
    if (node.status == org::NodeStatus::Running ||
        node.status == org::NodeStatus::Error) {
      return {};
    }
    const std::string rendered = RenderAssistantBodyWithRawChildren(doc, node);
    if (!rendered.empty()) {
      return "[ASSISTANT] " + rendered;
    }
    if (!node.title.empty()) {
      return "[ASSISTANT] " + node.title;
    }
  }
  return {};
}

bool IsActiveSummaryBarrier(const org::OrgNode& n) {
  return n.kind == org::NodeKind::Summary && !IsExcluded(n) &&
         n.status != org::NodeStatus::Running &&
         n.status != org::NodeStatus::Error &&
         n.status != org::NodeStatus::Cancelled &&
         !util::TrimAllWs(n.body).empty();
}

class ContextBuilder {
 public:
  ContextBuilder(const org::OrgDocument& d,
                 const std::filesystem::path& sdir,
                 const std::filesystem::path& fdir,
                 bool leaf_only,
                 bool org_tools_hint,
                 std::string_view extra_sys)
      : doc_(d),
        session_dir_(sdir),
        fallback_dir_(fdir),
        merge_leaf_only_(leaf_only),
        include_org_tools_hint_(org_tools_hint),
        extra_system_prompt_(extra_sys) {}

  ContextResult Run(const org::OrgNode& target) {
    BuildDocOrder();
    CollectReachable(target.id, /*stop_at_summary=*/false, full_ancestor_dag_);
    CollectReachable(target.id, /*stop_at_summary=*/true, target_dag_);
    CollectSystemAndPinned(target);
    AssembleSystemPrompt(target);
    EmitPinnedContext();
    EmitDag(target.id);
    return std::move(result_);
  }

 private:
  void BuildDocOrder() {
    doc_order_.reserve(doc_.nodes.size());
    org::TraversePreOrder(doc_, [&](const org::OrgNode& n) {
      doc_order_.emplace(n.id, doc_order_.size());
    });
  }

  void SortByOrder(std::vector<std::string>& ids) const {
    std::ranges::sort(ids, [&](const std::string& a, const std::string& b) {
      const auto ia = doc_order_.find(a);
      const auto ib = doc_order_.find(b);
      const size_t oa = (ia == doc_order_.end()) ? SIZE_MAX : ia->second;
      const size_t ob = (ib == doc_order_.end()) ? SIZE_MAX : ib->second;
      return oa < ob;
    });
  }

  // Full ancestor DAG for SYSTEM inheritance vs active dialogue DAG that stops
  // climbing past non-excluded SUMMARY checkpoints (so :pin: nodes above a
  // summary still survive compaction via <pinned_context>).
  void CollectReachable(std::string_view id,
                        bool stop_at_summary,
                        std::unordered_set<std::string>& out) const {
    if (!out.emplace(id).second) {
      return;
    }
    const org::OrgNode* n = doc_.Find(id);
    if (!n) {
      return;
    }
    if (stop_at_summary && IsActiveSummaryBarrier(*n)) {
      return;
    }
    for (const auto& pid : EffectiveParents(doc_, *n)) {
      CollectReachable(pid, stop_at_summary, out);
    }
  }

  std::string FindActiveRoot(const org::OrgNode& target) const {
    std::string active_root = target.id;
    std::unordered_set<std::string_view> seen;
    const org::OrgNode* cur = &target;
    while (cur && !cur->parent_id.empty() && seen.insert(cur->id).second) {
      const org::OrgNode* p = doc_.Find(cur->parent_id);
      if (!p) {
        break;
      }
      active_root = p->id;
      cur = p;
    }
    return active_root;
  }

  bool IsFoldedIntoEmittedAncestor(const org::OrgNode& raw_node) const {
    if (raw_node.kind != org::NodeKind::Raw || raw_node.parent_id.empty()) {
      return false;
    }
    std::string top_raw = raw_node.id;
    std::unordered_set<std::string_view> seen;
    seen.insert(raw_node.id);
    const org::OrgNode* cur = doc_.Find(raw_node.parent_id);
    while (cur && cur->kind == org::NodeKind::Raw && !IsExcluded(*cur) &&
           seen.insert(cur->id).second) {
      top_raw = cur->id;
      cur = cur->parent_id.empty() ? nullptr : doc_.Find(cur->parent_id);
    }
    if (!cur || IsExcluded(*cur)) {
      return false;
    }
    const bool emits_raw_children = (cur->kind == org::NodeKind::User ||
                                     cur->kind == org::NodeKind::Assistant ||
                                     cur->kind == org::NodeKind::Merge ||
                                     cur->kind == org::NodeKind::System);
    if (!emits_raw_children || !target_dag_.contains(cur->id)) {
      return false;
    }
    return cur->kind == org::NodeKind::Assistant ||
           cur->kind == org::NodeKind::User ||
           org::IsPureRawSubtree(doc_, top_raw);
  }

  bool RecordPinnedNode(const org::OrgNode& n) {
    if (IsExcluded(n) || !org::HasTag(n, "pin")) {
      return false;
    }
    if (n.kind == org::NodeKind::System) {
      sys_seen_.insert(n.id);
      if (!std::ranges::contains(system_node_ids_, n.id)) {
        system_node_ids_.push_back(n.id);
      }
      return true;
    }
    if (n.kind != org::NodeKind::User && n.kind != org::NodeKind::Merge &&
        n.kind != org::NodeKind::Assistant && n.kind != org::NodeKind::Raw) {
      return false;
    }
    if (n.kind == org::NodeKind::Assistant &&
        (n.status == org::NodeStatus::Running ||
         n.status == org::NodeStatus::Error)) {
      return false;
    }
    if (n.kind != org::NodeKind::Raw && target_dag_.contains(n.id)) {
      return true;
    }
    if (IsFoldedIntoEmittedAncestor(n)) {
      return true;
    }
    if (pinned_seen_.insert(n.id).second) {
      pinned_node_ids_.push_back(n.id);
    }
    return true;
  }

  void WalkActivePins(std::string_view id, bool covered_by_pinned_raw) {
    if (!pin_visit_.emplace(id).second) {
      return;
    }
    const org::OrgNode* n = doc_.Find(id);
    if (!n) {
      return;
    }
    bool emits_raw = false;
    if (!covered_by_pinned_raw && RecordPinnedNode(*n)) {
      emits_raw = (n->kind == org::NodeKind::User ||
                   n->kind == org::NodeKind::Assistant ||
                   n->kind == org::NodeKind::Merge ||
                   n->kind == org::NodeKind::System ||
                   n->kind == org::NodeKind::Raw);
    }
    for (const auto& cid : n->children) {
      const org::OrgNode* child = doc_.Find(cid);
      const bool child_covered =
          child && !IsExcluded(*child) && child->kind == org::NodeKind::Raw &&
          (covered_by_pinned_raw ||
           (emits_raw && (n->kind == org::NodeKind::Assistant ||
                          org::IsPureRawSubtree(doc_, cid))));
      WalkActivePins(cid, child_covered);
    }
  }

  void CollectSystemAndPinned(const org::OrgNode& target) {
    const std::string active_root = FindActiveRoot(target);
    for (const auto& rid : doc_.root_ids) {
      if (rid == active_root) {
        break;
      }
      const org::OrgNode* rn = doc_.Find(rid);
      if (rn && rn->kind == org::NodeKind::System && !IsExcluded(*rn) &&
          sys_seen_.insert(rid).second) {
        system_node_ids_.push_back(rid);
      }
    }
    for (const auto& id : full_ancestor_dag_) {
      const org::OrgNode* n = doc_.Find(id);
      if (n && n->kind == org::NodeKind::System && !IsExcluded(*n) &&
          sys_seen_.insert(id).second) {
        system_node_ids_.push_back(id);
      }
    }

    // Collect :pin: nodes: root headings with :pin: apply file-wide, while
    // nested headings with :pin: apply across the active root subtree.
    for (const auto& rid : doc_.root_ids) {
      if (rid == active_root) {
        continue;
      }
      if (const org::OrgNode* rn = doc_.Find(rid)) {
        RecordPinnedNode(*rn);
      }
    }
    WalkActivePins(active_root, false);
    SortByOrder(pinned_node_ids_);
    SortByOrder(system_node_ids_);
  }

  void AssembleSystemPrompt(const org::OrgNode& target) {
    std::vector<std::string> system_parts;
    for (const auto& [k, v] : doc_.file_keywords) {
      if (util::EqualsIgnoreCaseAscii(k, "SYSTEM") && !v.empty()) {
        system_parts.push_back(v);
      }
    }
    for (const auto& sid : system_node_ids_) {
      if (const org::OrgNode* sn = doc_.Find(sid)) {
        std::string txt = RenderNodeWithRawChildren(doc_, *sn);
        if (!txt.empty()) {
          system_parts.push_back(std::move(txt));
        }
      }
    }
    if (!extra_system_prompt_.empty()) {
      system_parts.emplace_back(extra_system_prompt_);
    }
    if (include_org_tools_hint_) {
      system_parts.push_back(
          "Session graph note: you are replying to node id \"" + target.id +
          "\". You receive the current linear thread and enclosing ancestor "
          "headings; side branches, other root topics, and inline [[id:...]] "
          "references are omitted by default (unless tagged :pin:). Call "
          "org_outline, org_read_node, or org_get_branch when you need context "
          "from other nodes in this .org session; read_file, write_file, "
          "edit_file, list_dir, grep, and run_command operate inside the "
          "workspace directory; use read_secret (never run_command) whenever "
          "you need to read passwords, API keys, or tokens (e.g. via pass) so "
          "secret values are masked as ***** in the .org log.");
    }
    for (size_t i = 0; i < system_parts.size(); ++i) {
      if (i > 0) {
        result_.system_prompt += "\n\n";
      }
      result_.system_prompt += system_parts[i];
    }
  }

  void EmitPinnedContext() {
    if (pinned_node_ids_.empty()) {
      return;
    }
    std::string pin_block;
    std::vector<ImageAttachment> pin_images;
    for (const auto& pid : pinned_node_ids_) {
      const org::OrgNode* pn = doc_.Find(pid);
      if (!pn || IsExcluded(*pn)) {
        continue;
      }
      std::string text;
      if (pn->kind == org::NodeKind::Assistant) {
        text = RenderAssistantBodyWithRawChildren(doc_, *pn);
        if (text.empty()) {
          text = pn->title;
        }
      } else {
        text = RenderNodeWithRawChildren(doc_, *pn);
      }
      if (pn->kind != org::NodeKind::Assistant) {
        ExtractImageAttachments(text, session_dir_, fallback_dir_, pin_images);
      }
      if (text.empty()) {
        continue;
      }
      if (!pin_block.empty()) {
        pin_block += "\n\n";
      }
      const std::string_view role = (pn->kind == org::NodeKind::Raw)
                                        ? "NOTE"
                                        : org::NodeKindLabel(pn->kind);
      pin_block += "<pinned id=\"" + EscapeAttr(pn->id) + "\" role=\"" +
                   std::string(role) + "\" title=\"" + EscapeAttr(pn->title) +
                   "\">\n" + text + "\n</pinned>";
    }
    if (!pin_block.empty() || !pin_images.empty()) {
      Message pm;
      pm.role = Role::User;
      pm.text = "<pinned_context>\n" + pin_block + "\n</pinned_context>";
      pm.images = std::move(pin_images);
      PushMessage(result_.messages, std::move(pm));
    }
  }

  void EmitSingleNode(const org::OrgNode& node) {
    if (!emitted_.insert(node.id).second || IsExcluded(node)) {
      return;
    }
    if (node.kind == org::NodeKind::User || node.kind == org::NodeKind::Merge) {
      Message m;
      m.role = Role::User;
      m.text = RenderNodeWithRawChildren(doc_, node);
      ExtractImageAttachments(m.text, session_dir_, fallback_dir_, m.images);
      if (!m.text.empty() || !m.images.empty()) {
        PushMessage(result_.messages, std::move(m));
      }
    } else if (node.kind == org::NodeKind::Assistant) {
      AppendAssistantMessages(doc_, node, result_.messages);
    } else if (node.kind == org::NodeKind::Summary) {
      if (!IsActiveSummaryBarrier(node)) {
        return;
      }
      const std::string body = RenderNodeWithRawChildren(doc_, node);
      if (!body.empty()) {
        Message sm;
        sm.role = Role::User;
        sm.text = "<conversation_summary>\n" + body + "\n</conversation_summary>";
        PushMessage(result_.messages, std::move(sm));
        Message ack;
        ack.role = Role::Assistant;
        ack.text = "Understood. Continuing from this summary.";
        PushMessage(result_.messages, std::move(ack));
      }
    }
  }

  bool ResolveMergeLeaf(const org::OrgNode& merge_node) const {
    if (const auto mm = org::GetProperty(merge_node, "MERGE_MODE")) {
      if (util::EqualsIgnoreCaseAscii(*mm, "leaf")) return true;
      if (util::EqualsIgnoreCaseAscii(*mm, "branch")) return false;
    }
    return merge_leaf_only_;
  }

  void EmitMergeBranches(const org::OrgNode& merge_node,
                         const std::vector<std::string>& parents) {
    // Emit shared ancestors (reachable from >= 2 parents) once first in
    // document order for clean prefix deduplication.
    std::vector<std::unordered_set<std::string>> branch_sets(parents.size());
    std::unordered_map<std::string, size_t> reach_count;
    for (size_t i = 0; i < parents.size(); ++i) {
      CollectReachable(parents[i], /*stop_at_summary=*/true, branch_sets[i]);
      for (const auto& aid : branch_sets[i]) {
        if (!emitted_.contains(aid)) {
          reach_count[aid] += 1;
        }
      }
    }
    std::vector<std::string> shared;
    for (const auto& [aid, cnt] : reach_count) {
      if (cnt >= 2) {
        shared.push_back(aid);
      }
    }
    SortByOrder(shared);
    for (const auto& sid : shared) {
      if (const org::OrgNode* sn = doc_.Find(sid)) {
        if (EffectiveParents(doc_, *sn).size() > 1) {
          EmitDag(sid);
        } else {
          EmitSingleNode(*sn);
        }
      }
    }

    const bool leaf_only = ResolveMergeLeaf(merge_node);
    std::string branches_text;
    std::vector<ImageAttachment> branch_images;
    for (size_t i = 0; i < parents.size(); ++i) {
      const org::OrgNode* pnode = doc_.Find(parents[i]);
      if (!pnode) {
        continue;
      }
      std::string body_acc;
      if (leaf_only) {
        if (!IsExcluded(*pnode)) {
          body_acc = FormatBranchNodeSnippet(doc_, *pnode);
          if (pnode->kind == org::NodeKind::User ||
              pnode->kind == org::NodeKind::Merge) {
            ExtractImageAttachments(body_acc, session_dir_, fallback_dir_,
                                    branch_images);
          }
        }
        for (const auto& aid : branch_sets[i]) {
          emitted_.insert(aid);
        }
      } else {
        std::vector<std::string> tail;
        for (const auto& aid : branch_sets[i]) {
          if (!emitted_.contains(aid)) {
            tail.push_back(aid);
          }
        }
        SortByOrder(tail);
        for (const auto& tid : tail) {
          emitted_.insert(tid);
          const org::OrgNode* tn = doc_.Find(tid);
          if (!tn || IsExcluded(*tn)) {
            continue;
          }
          const std::string piece = FormatBranchNodeSnippet(doc_, *tn);
          if (!piece.empty()) {
            if (!body_acc.empty()) {
              body_acc += "\n\n";
            }
            body_acc += piece;
            if (tn->kind == org::NodeKind::User ||
                tn->kind == org::NodeKind::Merge) {
              ExtractImageAttachments(piece, session_dir_, fallback_dir_,
                                      branch_images);
            }
          }
        }
      }
      if (!body_acc.empty()) {
        if (!branches_text.empty()) {
          branches_text += "\n\n";
        }
        branches_text += "<branch id=\"" + EscapeAttr(pnode->id) +
                         "\" title=\"" + EscapeAttr(pnode->title) + "\">\n" +
                         body_acc + "\n</branch>";
      }
    }

    if (!branches_text.empty() || !branch_images.empty()) {
      Message bm;
      bm.role = Role::User;
      bm.text = std::move(branches_text);
      bm.images = std::move(branch_images);
      PushMessage(result_.messages, std::move(bm));
    }
  }

  void EmitDag(std::string_view id) {
    const std::string key(id);
    if (emitted_.contains(key) || !visiting_.insert(key).second) {
      return;
    }
    const org::OrgNode* node = doc_.Find(id);
    if (!node) {
      visiting_.erase(key);
      return;
    }
    if (IsActiveSummaryBarrier(*node)) {
      EmitSingleNode(*node);
      visiting_.erase(key);
      return;
    }
    const auto parents = EffectiveParents(doc_, *node);
    if (parents.size() <= 1) {
      if (!parents.empty()) {
        EmitDag(parents.front());
      }
    } else {
      EmitMergeBranches(*node, parents);
    }
    EmitSingleNode(*node);
    visiting_.erase(key);
  }

  const org::OrgDocument& doc_;
  const std::filesystem::path& session_dir_;
  const std::filesystem::path& fallback_dir_;
  bool merge_leaf_only_ = false;
  bool include_org_tools_hint_ = false;
  std::string_view extra_system_prompt_;

  ContextResult result_;
  std::unordered_map<std::string, size_t> doc_order_;
  std::unordered_set<std::string> full_ancestor_dag_;
  std::unordered_set<std::string> target_dag_;
  std::vector<std::string> system_node_ids_;
  std::unordered_set<std::string> sys_seen_;
  std::vector<std::string> pinned_node_ids_;
  std::unordered_set<std::string> pinned_seen_;
  std::unordered_set<std::string> pin_visit_;
  std::unordered_set<std::string> emitted_;
  std::unordered_set<std::string> visiting_;
};

}  // namespace

ContextResult BuildContext(const org::OrgDocument& doc,
                           std::string_view target_node_id,
                           const std::filesystem::path& session_dir,
                           const std::filesystem::path& fallback_dir,
                           bool merge_leaf_only,
                           bool include_org_tools_hint,
                           std::string_view extra_system_prompt) {
  const org::OrgNode* target = doc.Find(target_node_id);
  if (!target) {
    return {};
  }
  ContextBuilder builder(doc, session_dir, fallback_dir, merge_leaf_only,
                         include_org_tools_hint, extra_system_prompt);
  return builder.Run(*target);
}

BranchContextMetrics ComputeBranchContextMetrics(
    const org::OrgDocument& doc,
    std::string_view node_id,
    const ResolvedConfig* resolved_cfg) {
  BranchContextMetrics m;
  if (resolved_cfg) {
    m.context_window = resolved_cfg->context_window;
  }
  const org::OrgNode* cur = doc.Find(node_id);
  if (!cur) {
    return m;
  }

  auto parse_i64_prop = [](const org::OrgNode& n, std::string_view key) -> int64_t {
    const auto raw = org::GetProperty(n, key);
    if (!raw || raw->empty()) {
      return 0;
    }
    char* end = nullptr;
    const std::string s(*raw);
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (end == s.c_str() || v < 0) {
      return 0;
    }
    return static_cast<int64_t>(v);
  };

  std::unordered_set<std::string> visited;
  bool hit_last_input = false;
  bool past_summary = false;
  size_t tail_bytes = 0;

  while (cur && visited.insert(cur->id).second) {
    if (!IsExcluded(*cur)) {
      if (cur->kind == org::NodeKind::Assistant) {
        const int64_t in_tok = parse_i64_prop(*cur, "INPUT_TOKENS");
        const int64_t out_tok = parse_i64_prop(*cur, "OUTPUT_TOKENS");
        const int64_t cr_tok = parse_i64_prop(*cur, "CACHE_READ_TOKENS");
        const int64_t cw_tok = parse_i64_prop(*cur, "CACHE_WRITE_TOKENS");
        m.total_input_tokens += in_tok;
        m.total_output_tokens += out_tok;
        m.total_cache_read_tokens += cr_tok;
        m.total_cache_write_tokens += cw_tok;
        if (!past_summary && !hit_last_input && in_tok > 0) {
          m.last_input_tokens = in_tok + out_tok +
                                ((resolved_cfg &&
                                  resolved_cfg->protocol ==
                                      WireProtocol::AnthropicMessages)
                                     ? (cr_tok + cw_tok)
                                     : 0);
          hit_last_input = true;
        }
      }
      if (!past_summary && !hit_last_input &&
          (cur->kind == org::NodeKind::User ||
           cur->kind == org::NodeKind::Merge ||
           cur->kind == org::NodeKind::Assistant ||
           cur->kind == org::NodeKind::Summary)) {
        tail_bytes += cur->title.size() + cur->body.size();
      }
      if (cur->kind == org::NodeKind::Summary) {
        past_summary = true;
      }
    }
    const std::string next_id = org::ContextParentId(doc, cur->id);
    cur = next_id.empty() ? nullptr : doc.Find(next_id);
  }
  m.estimated_tail_tokens = static_cast<int64_t>((tail_bytes + 3) / 4);

  if (resolved_cfg && (resolved_cfg->price_input_per_1m.has_value() ||
                       resolved_cfg->price_output_per_1m.has_value())) {
    const double pin = resolved_cfg->price_input_per_1m.value_or(0.0);
    const double pout = resolved_cfg->price_output_per_1m.value_or(0.0);
    const double pcr = resolved_cfg->price_cache_read_per_1m.value_or(pin);
    const double pcw = resolved_cfg->price_cache_write_per_1m.value_or(pin);
    int64_t uncached_in = m.total_input_tokens;
    if (resolved_cfg->protocol != WireProtocol::AnthropicMessages) {
      uncached_in = std::max<int64_t>(
          0, m.total_input_tokens - m.total_cache_read_tokens);
    }
    const double usd =
        (static_cast<double>(uncached_in) * pin +
         static_cast<double>(m.total_cache_read_tokens) * pcr +
         static_cast<double>(m.total_cache_write_tokens) * pcw +
         static_cast<double>(m.total_output_tokens) * pout) /
        1'000'000.0;
    m.cost_usd = usd;
  }
  return m;
}

ContextResult BuildCompactionRequest(const ContextResult& conversation_ctx,
                                     std::string_view focus_instruction) {
  ContextResult out;
  out.system_prompt =
      "You are compacting a conversation branch into a durable Org-mode "
      "checkpoint summary that will replace prior turns in context. Be concise "
      "and factual. Preserve exact file paths, symbol names, commands, "
      "decisions, constraints, and unresolved issues. Output clean Org-mode "
      "bullets (no top-level * headings; use '-' lists).";

  std::string transcript;
  for (const auto& msg : conversation_ctx.messages) {
    if (!transcript.empty()) {
      transcript += "\n\n";
    }
    if (msg.role == Role::User) {
      transcript += "[USER]\n" + msg.text;
    } else if (msg.role == Role::Assistant) {
      transcript += "[ASSISTANT]\n" + msg.text;
      for (const auto& tc : msg.tool_calls) {
        transcript += "\n(tool call: " + tc.name + ")";
      }
    } else if (msg.role == Role::Tool) {
      transcript += "[TOOL " + msg.tool_name + "]\n" +
                    util::TruncateUtf8Prefix(msg.text, 1200);
    }
  }

  std::string prompt =
      "Summarize the conversation below under these short bullet sections:\n"
      "- *Goal* :: what the user is working toward\n"
      "- *Decisions* :: resolved design choices and constraints\n"
      "- *Completed* :: files modified, tests run, and verified facts\n"
      "- *Open / Next* :: remaining tasks or blockers\n";
  if (!focus_instruction.empty()) {
    prompt += "\nExtra focus requested by user: " +
              std::string(focus_instruction) + "\n";
  }
  prompt += "\n<transcript>\n" + transcript + "\n</transcript>";

  Message um;
  um.role = Role::User;
  um.text = std::move(prompt);
  out.messages.push_back(std::move(um));
  return out;
}

}  // namespace orgness::llm
