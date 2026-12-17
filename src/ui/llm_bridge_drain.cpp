#include "ui/llm_bridge_internal.hpp"

#include "llm/context.hpp"
#include "llm/instructions.hpp"
#include "llm/policy.hpp"
#include "llm/subagents.hpp"
#include "org/dialogue.hpp"
#include "org/escape.hpp"
#include "ui/platform_io.hpp"
#include "util/hooks.hpp"
#include "util/log.hpp"

#include <optional>
#include <utility>
#include <vector>

namespace orgness::ui {

namespace {

size_t CountPersistedTools(const std::vector<llm::CompletedStep>& steps) {
  size_t count = 0;
  for (const auto& step : steps) {
    for (const auto& rec : step.tools) {
      if (rec.persist_node) {
        ++count;
      }
    }
  }
  return count;
}

bool HasPersistedTools(const std::vector<llm::CompletedStep>& steps) {
  return CountPersistedTools(steps) > 0;
}

bool IsLivePlaceholderTitle(std::string_view title) {
  if (title.empty() || title == "...") {
    return true;
  }
  for (const std::string_view prefix :
       {"THINKING", "STREAMING", "RUNNING", "WAITING"}) {
    if (title == prefix) {
      return true;
    }
    if (title.size() > prefix.size() + 2 && title.starts_with(prefix) &&
        title.substr(prefix.size()).starts_with(" (") && title.back() == ')') {
      return true;
    }
  }
  return false;
}

std::string SanitizeErrorHeadline(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  bool prev_space = false;
  for (char c : raw) {
    if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
      if (!out.empty() && !prev_space) {
        out.push_back(' ');
        prev_space = true;
      }
    } else {
      out.push_back(c);
      prev_space = false;
    }
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

}  // namespace

void LlmBridge::Impl::AppendPersistedTools(
    const std::string& assistant_id,
    const std::vector<llm::CompletedStep>& steps,
    std::unordered_set<std::string>& folded_set) {
  std::vector<std::pair<int, org::ToolNodeRecord>> batch;
  for (const auto& step : steps) {
    for (const auto& rec : step.tools) {
      if (!rec.persist_node) continue;
      org::ToolNodeRecord copy = rec;
      copy.collapsed = true;
      batch.emplace_back(step.step_number, std::move(copy));
    }
  }
  if (batch.empty()) {
    return;
  }
  auto& doc = dv.Doc();
  std::string group_id;
  bool created_group = false;
  std::vector<std::string> added_ids;
  if (!org::AppendToolNodesBatch(doc, assistant_id, batch, &group_id,
                                 &created_group, &added_ids)) {
    return;
  }
  if (created_group && !group_id.empty()) {
    folded_set.insert(group_id);
  }
  for (const auto& tid : added_ids) {
    folded_set.insert(tid);
  }
  if (!group_id.empty()) {
    if (org::OrgNode* grp = doc.Find(group_id)) {
      grp->collapsed = folded_set.contains(group_id);
    }
  }
}

void LlmBridge::Impl::HandleStreamingUpdate(const llm::RunUpdate& u) {
  const bool got_completed_steps = !u.completed_steps.empty();
  size_t deferred_tool_count = 0;
  if (got_completed_steps) {
    auto& acc = deferred_tool_steps[u.assistant_node_id];
    acc.insert(acc.end(), u.completed_steps.begin(), u.completed_steps.end());
    deferred_tool_count = CountPersistedTools(acc);
  } else if (const auto it = deferred_tool_steps.find(u.assistant_node_id);
             it != deferred_tool_steps.end()) {
    deferred_tool_count = CountPersistedTools(it->second);
  }
  const bool persisted_tools = HasPersistedTools(u.completed_steps);
  if (!u.has_live && !persisted_tools) {
    return;
  }
  auto& doc = dv.Doc();

  std::string live_title =
      u.waiting_approval
          ? "WAITING"
          : (!u.live_tool_output.empty()
                 ? "RUNNING"
                 : (u.live_text.empty() ? "THINKING" : "STREAMING"));
  if (deferred_tool_count > 0) {
    live_title += " (" + std::to_string(deferred_tool_count) +
                  (deferred_tool_count == 1 ? " tool)" : " tools)");
  }

  std::string live_thinking;
  std::string live_body;
  if (u.has_live) {
    live_thinking = u.live_thinking;
    live_body = u.live_text;
    if (!u.live_tool_output.empty()) {
      if (!live_body.empty() && live_body.back() != '\n') {
        live_body.push_back('\n');
      }
      live_body +=
          "#+begin_example\n" + org::EscapeOrgExampleBody(u.live_tool_output);
      if (!live_body.empty() && live_body.back() != '\n') {
        live_body.push_back('\n');
      }
      live_body += "#+end_example";
    }
  } else if (const auto* cur = doc.Find(u.assistant_node_id)) {
    live_thinking = cur->thinking;
    live_body = cur->body;
  } else {
    return;
  }

  size_t old_len = 0;
  std::string formatted;
  std::ptrdiff_t delta = 0;
  if (!org::UpdateAssistantNodeInPlace(doc, u.assistant_node_id, live_title,
                                       live_thinking, live_body, {}, old_len,
                                       formatted, delta)) {
    return;
  }
  dv.ApplyAssistantLiveUpdate(u.assistant_node_id, old_len, formatted, delta);
}

void LlmBridge::Impl::TryAutoCompact(const std::string& assistant_node_id,
                                     const llm::RunFinal& fin) {
  const auto& doc = dv.Doc();
  const auto gcfg = global_config_cache.Get();
  const auto cfg_res = llm::ResolveConfig(doc, assistant_node_id, &gcfg);
  if (!cfg_res.Ok() || cfg_res.config.context_window <= 0) {
    return;
  }
  const int64_t used_in =
      fin.usage.input_tokens +
      ((cfg_res.config.protocol == llm::WireProtocol::AnthropicMessages)
           ? (fin.usage.cache_read_tokens + fin.usage.cache_write_tokens)
           : 0);
  const int64_t threshold_tokens = static_cast<int64_t>(
      static_cast<double>(cfg_res.config.context_window) *
      cfg_res.config.compact_threshold);
  if (used_in >= threshold_tokens && threshold_tokens > 0) {
    util::Log().info("auto-compacting after node='{}' used_in={} threshold={}",
                     assistant_node_id, used_in, threshold_tokens);
    LaunchCompaction(assistant_node_id, {}, {});
  }
}

void LlmBridge::Impl::HandleFinalState(const llm::RunUpdate& u,
                                       const org::OrgNode& existing) {
  auto& doc = dv.Doc();
  const auto comp_it = active_compactions.find(u.assistant_node_id);
  const bool is_compaction = (comp_it != active_compactions.end());
  ActiveCompactionInfo comp_info;
  if (is_compaction) {
    comp_info = comp_it->second;
    active_compactions.erase(comp_it);
  }
  const auto sub_it = active_subagent_calls.find(u.assistant_node_id);
  const bool is_subagent = (sub_it != active_subagent_calls.end());
  uint64_t subagent_req_id = 0;
  if (is_subagent) {
    subagent_req_id = sub_it->second;
    active_subagent_calls.erase(sub_it);
  }
  active_run_targets.erase(u.assistant_node_id);
  std::vector<llm::CompletedStep> all_steps;
  if (const auto def_it = deferred_tool_steps.find(u.assistant_node_id);
      def_it != deferred_tool_steps.end()) {
    all_steps = std::move(def_it->second);
    deferred_tool_steps.erase(def_it);
  }
  all_steps.insert(all_steps.end(), u.completed_steps.begin(),
                   u.completed_steps.end());

  const auto anchor = dv.CaptureCursorAnchor();
  auto folded = dv.SnapshotFoldedNodeIds();
  const auto& fin = *u.final_state;

  auto notify_subagent_parent = [&]() {
    if (!is_subagent) return;
    if (fin.status == org::NodeStatus::Done) {
      llm_runner.ResolveSubagent(
          subagent_req_id,
          llm::ToolOutput{fin.text.empty()
                              ? std::string("(subagent produced no text)")
                              : fin.text,
                          false, u.assistant_node_id, "", true});
    } else {
      const std::string msg =
          fin.error.empty()
              ? ("subagent ended with status: " +
                 std::string(org::NodeStatusLabel(fin.status)))
              : fin.error;
      llm_runner.ResolveSubagent(
          subagent_req_id,
          llm::ToolOutput{msg, true, u.assistant_node_id, "", true});
    }
  };

  const std::string ctx_parent =
      org::ContextParentId(doc, u.assistant_node_id);
  const std::string parent_fallback =
      ctx_parent.empty() ? existing.parent_id : ctx_parent;

  const bool has_recorded_work = !fin.text.empty() ||
                                 !existing.children.empty() ||
                                 HasPersistedTools(all_steps);
  if (fin.status == org::NodeStatus::Cancelled && !has_recorded_work) {
    std::string delete_root = u.assistant_node_id;
    std::string nav_fallback = parent_fallback;
    if (is_subagent) {
      if (const auto* puser = doc.Find(existing.parent_id);
          puser && org::GetProperty(*puser, "SUBAGENT") == "t" &&
          puser->children.size() == 1) {
        delete_root = puser->id;
        nav_fallback = puser->parent_id;
      }
    }
    org::DeleteSubtree(doc, delete_root);
    if (dv.ThreadMode() && (dv.ThreadRootTarget() == u.assistant_node_id ||
                            dv.ThreadRootTarget() == delete_root)) {
      dv.SetThreadMode(true, nav_fallback);
    }
    dv.SyncDirtyWithDisk();
    dv.LoadIntoView(false, folded);
    if ((anchor.node_id == u.assistant_node_id ||
         anchor.node_id == delete_root || !doc.Find(anchor.node_id)) &&
        !nav_fallback.empty()) {
      dv.JumpToNode(nav_fallback);
    } else {
      dv.RestoreCursorAnchor(anchor);
    }
    SetNote(TrKey(TextKey::NoteCancelled));
    notify_subagent_parent();
    return;
  }

  org::DocSnapshot before_turn = dv.CaptureDocSnapshot();
  org::DeleteSubtree(before_turn.doc, u.assistant_node_id);
  if (before_turn.cursor_node_id == u.assistant_node_id) {
    before_turn.cursor_node_id = parent_fallback;
  }
  if (before_turn.thread_root_target == u.assistant_node_id) {
    before_turn.thread_root_target = parent_fallback;
  }

  std::string final_body = fin.text;
  if (fin.status == org::NodeStatus::Error) {
    const std::string err_text =
        fin.error.empty() ? TrKey(TextKey::NoteLlmError) : fin.error;
    if (final_body.empty()) {
      final_body = err_text;
    } else if (!fin.error.empty()) {
      if (final_body.back() != '\n') {
        final_body.push_back('\n');
      }
      final_body += "\nERROR: " + fin.error;
    }
  }
  std::string final_title = existing.title;
  const bool is_placeholder = IsLivePlaceholderTitle(final_title);
  if (is_placeholder) {
    if (fin.status == org::NodeStatus::Error) {
      const std::string err_line = SanitizeErrorHeadline(fin.error);
      final_title = err_line.empty()
                        ? std::string("ERROR")
                        : ("ERROR " + TruncateDisplayCols(err_line, 72));
    } else if (!fin.title.empty()) {
      final_title = TruncateDisplayCols(fin.title, 80);
    } else {
      final_title = DeriveAssistantTitle(final_body, fin.status);
    }
  }
  std::vector<std::pair<std::string, std::string>> props = {
      {"STATUS", std::string(org::NodeStatusLabel(fin.status))},
  };
  if (fin.usage.input_tokens > 0) {
    props.emplace_back("INPUT_TOKENS", std::to_string(fin.usage.input_tokens));
  }
  if (fin.usage.output_tokens > 0) {
    props.emplace_back("OUTPUT_TOKENS",
                       std::to_string(fin.usage.output_tokens));
  }
  if (fin.usage.cache_read_tokens > 0) {
    props.emplace_back("CACHE_READ_TOKENS",
                       std::to_string(fin.usage.cache_read_tokens));
  }
  if (fin.usage.cache_write_tokens > 0) {
    props.emplace_back("CACHE_WRITE_TOKENS",
                       std::to_string(fin.usage.cache_write_tokens));
  }
  if (is_compaction && fin.status == org::NodeStatus::Done) {
    final_title = TrKey(TextKey::SummaryDefaultTitle);
    props.emplace_back("COLLAPSED", "t");
  }
  size_t old_len = 0;
  std::string formatted;
  std::ptrdiff_t delta = 0;
  org::UpdateAssistantNodeInPlace(doc, u.assistant_node_id, final_title,
                                  fin.thinking, final_body, props, old_len,
                                  formatted, delta);
  if (fin.status != org::NodeStatus::Error) {
    org::MaterializeNodeSubheadings(doc, u.assistant_node_id);
  }
  AppendPersistedTools(u.assistant_node_id, all_steps, folded);
  if (is_compaction && fin.status == org::NodeStatus::Done) {
    folded.insert(u.assistant_node_id);
    if (const auto* sn = doc.Find(u.assistant_node_id);
        sn && !sn->parent_id.empty()) {
      if (const auto* par = doc.Find(sn->parent_id)) {
        for (const auto& cid : par->children) {
          if (cid == u.assistant_node_id) break;
          if (const auto* sib = doc.Find(cid);
              sib && org::IsDialogueNode(*sib) &&
              sib->kind != org::NodeKind::System) {
            folded.insert(cid);
          }
        }
      }
    }
    if (!comp_info.drop_user_node_id.empty()) {
      if (const auto* du = doc.Find(comp_info.drop_user_node_id);
          du && du->children.empty()) {
        org::DeleteSubtree(doc, du->id);
      }
    }
  }
  dv.SetDirty(true);
  dv.LoadIntoView(false, folded);
  if (is_compaction && fin.status == org::NodeStatus::Done) {
    dv.JumpToNode(u.assistant_node_id);
  } else {
    dv.RestoreCursorAnchor(anchor);
  }
  dv.RecordEdit(std::move(before_turn),
                fin.status == org::NodeStatus::Error ? org::EditKind::LlmError
                                                     : org::EditKind::LlmTurn,
                TruncateDisplayCols(final_title, 28));
  if (!dv.Options().file_path.empty()) {
    dv.SaveDocument(/*force=*/false);
  }
  if (!dv.ExternalConflict()) {
    if (is_compaction && fin.status == org::NodeStatus::Done) {
      SetNote(TrKey(TextKey::NoteCompacted));
    } else if (fin.status == org::NodeStatus::Cancelled) {
      SetNote(TrKey(TextKey::NoteCancelled));
    } else if (fin.status == org::NodeStatus::Error) {
      SetNote(fin.error.empty() ? TrKey(TextKey::NoteLlmError)
                                : TruncateDisplayCols(fin.error, 80));
    }
  }
  notify_subagent_parent();

  if (!is_compaction && !is_subagent && fin.status == org::NodeStatus::Done &&
      !final_body.empty()) {
    TryAutoCompact(u.assistant_node_id, fin);
  }
}

void LlmBridge::Impl::DrainUpdates(bool allow_mutate) {
  if (!allow_mutate || llm_runner.ActiveCount() == 0) {
    return;
  }
  const auto updates = llm_runner.DrainUpdates();
  if (updates.empty()) {
    return;
  }
  auto& doc = dv.Doc();
  for (const auto& u : updates) {
    const org::OrgNode* existing = doc.Find(u.assistant_node_id);
    if (!existing) {
      active_run_targets.erase(u.assistant_node_id);
      active_compactions.erase(u.assistant_node_id);
      deferred_tool_steps.erase(u.assistant_node_id);
      if (const auto sub_it = active_subagent_calls.find(u.assistant_node_id);
          sub_it != active_subagent_calls.end()) {
        const uint64_t req_id = sub_it->second;
        active_subagent_calls.erase(sub_it);
        llm_runner.ResolveSubagent(
            req_id,
            llm::ToolOutput{"subagent node was removed before completion", true,
                            u.assistant_node_id, "", true});
      }
      llm_runner.Cancel(u.assistant_node_id);
      continue;
    }
    if (!u.final_state.has_value()) {
      HandleStreamingUpdate(u);
    } else {
      HandleFinalState(u, *existing);
    }
  }
}

void LlmBridge::Impl::DrainOrgMutations(bool allow_mutate) {
  if (!allow_mutate) return;
  const auto muts = llm_runner.DrainOrgMutations();
  if (muts.empty()) return;
  auto& doc = dv.Doc();
  const auto anchor = dv.CaptureCursorAnchor();
  const auto folded = dv.SnapshotFoldedNodeIds();
  const auto body_folded = dv.SnapshotBodyFoldedNodeIds();
  const auto inner_folds = dv.SnapshotInnerFolds();
  bool changed = false;
  for (const auto& m : muts) {
    org::DocSnapshot before = dv.CaptureDocSnapshot();
    llm::ToolOutput res = llm::ApplyOrgMutation(doc, m);
    if (!res.is_error && before.doc.raw_source != doc.raw_source) {
      std::string lbl =
          !m.title.empty()
              ? TruncateDisplayCols(m.title, 28)
              : (!m.keyword.empty() ? m.keyword : std::string("org"));
      dv.RecordEdit(std::move(before), org::EditKind::OrgTool, std::move(lbl));
      dv.SetDirty(true);
      changed = true;
    }
    llm_runner.ResolveOrgMutation(m.id, std::move(res));
  }
  if (changed) {
    dv.LoadIntoView(false, folded);
    if (!dv.ThreadMode()) {
      dv.ApplyFoldSets(folded, body_folded);
      dv.RestoreInnerFolds(inner_folds, {});
    }
    dv.RestoreCursorAnchor(anchor);
    ResyncScheduler();
    if (!dv.Options().file_path.empty()) {
      dv.SaveDocument(/*force=*/false);
    }
  }
}

void LlmBridge::Impl::DrainSubagentSpawns(bool allow_mutate) {
  if (!allow_mutate) return;
  const auto spawns = llm_runner.DrainSubagentSpawns();
  if (spawns.empty()) return;
  auto& doc = dv.Doc();
  const auto anchor = dv.CaptureCursorAnchor();
  auto folded = dv.SnapshotFoldedNodeIds();
  const auto body_folded = dv.SnapshotBodyFoldedNodeIds();
  const auto inner_folds = dv.SnapshotInnerFolds();
  bool tree_changed = false;
  const auto gcfg = global_config_cache.Get();
  const std::filesystem::path sdir = dv.SessionDir();
  const std::filesystem::path cwd = dv.EffectiveCwd();
  const std::filesystem::path ws_dir = cwd.empty() ? sdir : cwd;

  for (const auto& s : spawns) {
    std::string child_user_id;
    std::string child_asst_id;
    std::string spawn_err;
    if (!llm::SpawnSubagentBranch(doc, s, child_user_id, child_asst_id,
                                  &spawn_err)) {
      llm_runner.ResolveSubagent(
          s.id, llm::ToolOutput{spawn_err, true, s.role, "", true});
      continue;
    }
    folded.insert(child_user_id);
    tree_changed = true;
    dv.SetDirty(true);

    const auto cfg_res = llm::ResolveConfig(doc, child_user_id, &gcfg);
    if (!cfg_res.Ok()) {
      org::DeleteSubtree(doc, child_user_id);
      llm_runner.ResolveSubagent(
          s.id, llm::ToolOutput{"subagent config error: " + cfg_res.error,
                                true, s.role, "", true});
      continue;
    }
    std::string extra_sys =
        "You are a focused subagent (role: " + s.role +
        "). Return a concise, self-contained answer to the delegated task; "
        "your final reply is handed back to the parent agent.";
    if (const std::string agents_txt = llm::LoadAgentsInstructions(ws_dir);
        !agents_txt.empty()) {
      extra_sys += "\n\n" + agents_txt;
    }
    llm::ContextResult ctx = llm::BuildContext(
        doc, child_user_id, sdir, cwd, cfg_res.config.merge_leaf_only,
        /*include_org_tools_hint=*/true, extra_sys);

    llm::RunRequest req;
    req.assistant_node_id = child_asst_id;
    req.target_node_id = child_user_id;
    req.config = cfg_res.config;
    req.context = std::move(ctx);
    req.doc_snapshot = std::make_shared<const org::OrgDocument>(doc);
    req.session_path = dv.Options().file_path;
    req.workspace_dir = ws_dir;
    req.generate_title = false;
    const ResolvedTurnMode sub_mode = ResolveTurnMode(doc.Find(child_user_id));
    req.plan_mode = s.readonly || sub_mode.plan_mode;
    req.record_tool_artifacts = false;
    req.require_tool_approval = true;
    req.tool_approval_mode =
        (!req.plan_mode && sub_mode.dangerous_mode)
            ? llm::ToolApprovalMode::Auto
            : llm::ToolApprovalMode::Ask;
    req.policy = llm::PolicyEngine::FromGlobalConfig(gcfg);
    req.hooks = util::ParseHooksFromConfig(gcfg);
    req.subagent_depth = s.depth;
    req.parent_run_id = s.parent_assistant_id;
    if (llm_runner.StartRun(std::move(req))) {
      active_run_targets[child_asst_id] = child_user_id;
      active_subagent_calls[child_asst_id] = s.id;
    } else {
      org::DeleteSubtree(doc, child_user_id);
      llm_runner.ResolveSubagent(
          s.id, llm::ToolOutput{"failed to start subagent run", true, s.role,
                                "", true});
    }
  }
  if (tree_changed) {
    dv.LoadIntoView(false, folded);
    if (!dv.ThreadMode()) {
      dv.ApplyFoldSets(folded, body_folded);
      dv.RestoreInnerFolds(inner_folds, {});
    }
    dv.RestoreCursorAnchor(anchor);
  }
}

void LlmBridge::Impl::Shutdown() {
  if (shut_down) {
    return;
  }
  shut_down = true;
  llm_runner.CancelAllAndJoin();
  const auto updates = llm_runner.DrainUpdates();
  auto& doc = dv.Doc();
  auto folded = dv.SnapshotFoldedNodeIds();
  bool persisted_any = false;
  bool doc_mutated = false;

  for (const auto& u : updates) {
    if (!u.completed_steps.empty()) {
      auto& acc = deferred_tool_steps[u.assistant_node_id];
      acc.insert(acc.end(), u.completed_steps.begin(), u.completed_steps.end());
    }
    const auto* existing = doc.Find(u.assistant_node_id);
    if (!existing || !u.final_state.has_value()) {
      continue;
    }
    const auto& fin = *u.final_state;
    std::vector<llm::CompletedStep> all_steps;
    if (const auto it = deferred_tool_steps.find(u.assistant_node_id);
        it != deferred_tool_steps.end()) {
      all_steps = std::move(it->second);
      deferred_tool_steps.erase(it);
    }
    const bool has_work = !fin.text.empty() || !existing->children.empty() ||
                          HasPersistedTools(all_steps);
    if (fin.status == org::NodeStatus::Cancelled && !has_work) {
      if (active_subagent_calls.contains(u.assistant_node_id)) {
        if (const auto* puser = doc.Find(existing->parent_id);
            puser && org::GetProperty(*puser, "SUBAGENT") == "t" &&
            puser->children.size() == 1) {
          org::DeleteSubtree(doc, puser->id);
          doc_mutated = true;
          continue;
        }
      }
      org::DeleteSubtree(doc, u.assistant_node_id);
      doc_mutated = true;
      continue;
    }
    std::string final_title = existing->title;
    if (IsLivePlaceholderTitle(final_title)) {
      final_title = DeriveAssistantTitle(fin.text, fin.status);
    }
    std::vector<std::pair<std::string, std::string>> props = {
        {"STATUS", std::string(org::NodeStatusLabel(fin.status))},
    };
    size_t old_len = 0;
    std::string formatted;
    std::ptrdiff_t delta = 0;
    org::UpdateAssistantNodeInPlace(doc, u.assistant_node_id, final_title,
                                    fin.thinking, fin.text, props, old_len,
                                    formatted, delta);
    AppendPersistedTools(u.assistant_node_id, all_steps, folded);
    persisted_any = true;
    doc_mutated = true;
  }

  for (auto& [aid, steps] : deferred_tool_steps) {
    if (!doc.Find(aid) || !HasPersistedTools(steps)) {
      continue;
    }
    AppendPersistedTools(aid, steps, folded);
    persisted_any = true;
    doc_mutated = true;
  }

  deferred_tool_steps.clear();
  active_run_targets.clear();
  active_compactions.clear();
  active_subagent_calls.clear();

  if (doc_mutated) {
    dv.SyncDirtyWithDisk();
    if (persisted_any && !dv.ExternalConflict() &&
        !dv.Options().file_path.empty()) {
      dv.History().CommitEdit(dv.History().CurrentSource(), std::nullopt,
                              doc.raw_source, std::nullopt,
                              org::EditKind::LlmTurn, "shutdown flush");
      dv.MarkHistoryDirty();
      (void)dv.SaveDocument(false);
    }
  }
}

}  // namespace orgness::ui
