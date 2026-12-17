#include "ui/llm_bridge_internal.hpp"

#include "llm/context.hpp"
#include "llm/instructions.hpp"
#include "llm/policy.hpp"
#include "org/dialogue.hpp"
#include "ui/platform_io.hpp"
#include "util/hooks.hpp"
#include "util/log.hpp"
#include "util/text.hpp"

#include <unordered_set>
#include <utility>
#include <vector>

namespace orgness::ui {

ResolvedTurnMode LlmBridge::Impl::ResolveTurnMode(
    const org::OrgNode* cur) const {
  if (plan_mode) {
    return {.plan_mode = true, .dangerous_mode = false};
  }
  const auto& doc = dv.Doc();
  std::optional<std::string_view> doc_mode;
  if (cur) {
    const org::OrgNode* pwalk = cur;
    std::unordered_set<std::string_view> pseen;
    while (pwalk && pseen.insert(pwalk->id).second) {
      if (const auto nm = org::GetProperty(*pwalk, "MODE")) {
        const std::string_view trimmed = util::TrimAllWs(*nm);
        if (!trimmed.empty()) {
          doc_mode = trimmed;
          break;
        }
      }
      pwalk = pwalk->parent_id.empty() ? nullptr : doc.Find(pwalk->parent_id);
    }
  }
  if (!doc_mode.has_value()) {
    if (const auto fm = doc.GetFileKeyword("MODE")) {
      const std::string_view trimmed = util::TrimAllWs(*fm);
      if (!trimmed.empty()) {
        doc_mode = trimmed;
      }
    }
  }
  if (doc_mode.has_value()) {
    if (util::EqualsIgnoreCaseAscii(*doc_mode, "plan")) {
      return {.plan_mode = true, .dangerous_mode = false};
    }
    if (util::EqualsIgnoreCaseAscii(*doc_mode, "dangerous")) {
      return {.plan_mode = false, .dangerous_mode = true};
    }
  }
  return {.plan_mode = false, .dangerous_mode = dangerous_mode};
}

void LlmBridge::Impl::SyncCachedTurnMode() {
  const std::string cur_id = dv.ActiveNodeId();
  cached_turn_mode =
      ResolveTurnMode(cur_id.empty() ? nullptr : dv.Doc().Find(cur_id));
}

std::string LlmBridge::Impl::BuildExtraSystemPrompt(
    const std::filesystem::path& ws_dir,
    std::string_view triggered_skill_prompt) const {
  std::string extra_sys;
  if (const std::string agents_txt = llm::LoadAgentsInstructions(ws_dir);
      !agents_txt.empty()) {
    extra_sys += agents_txt;
  }
  if (const std::string mem_txt = llm::LoadMemoryContextSnippet();
      !mem_txt.empty()) {
    if (!extra_sys.empty()) extra_sys += "\n\n";
    extra_sys += mem_txt;
  }
  if (!triggered_skill_prompt.empty()) {
    if (!extra_sys.empty()) extra_sys += "\n\n";
    extra_sys.append(triggered_skill_prompt);
  }
  return extra_sys;
}

void LlmBridge::Impl::StartNewUserDraft(bool as_branch) {
  auto& doc = dv.Doc();
  std::string target = dv.ActiveNodeId();
  // For linear continuation (Ctrl+N), climb out of read-only Raw subheadings
  // and Tool/Step nodes to the enclosing dialogue node. For explicit branching
  // (Ctrl+B), climb out of Tool/Step nodes to the enclosing ASSISTANT while
  // keeping Raw subheadings as direct branch targets.
  auto should_climb = [&](const org::OrgNode& n) -> bool {
    if (n.kind == org::NodeKind::Tool || n.kind == org::NodeKind::Step) {
      return true;
    }
    return !as_branch && n.kind == org::NodeKind::Raw &&
           org::IsNodeReadOnly(doc, n.id);
  };
  if (const org::OrgNode* t = doc.Find(target); t && should_climb(*t)) {
    std::unordered_set<std::string_view> seen;
    while (t && should_climb(*t) && !t->parent_id.empty() &&
           seen.insert(t->id).second) {
      t = doc.Find(t->parent_id);
    }
    if (t) target = t->id;
  }
  const auto folded = dv.SnapshotFoldedNodeIds();
  org::DocSnapshot before = dv.CaptureDocSnapshot();
  const org::OrgNode* cur = doc.Find(target);
  bool inserted_as_sibling = false;
  std::string id;
  if (!cur) {
    id = org::AddChildNode(doc, "", org::NodeKind::User, "");
  } else if (!as_branch && !org::HasFollowingDialogueSibling(doc, target)) {
    inserted_as_sibling = true;
    id = org::AddSiblingNode(doc, target, org::NodeKind::User, "");
  } else {
    std::vector<std::pair<std::string, std::string>> props;
    if (org::HasDialogueChild(doc, target)) {
      props.emplace_back("THREAD", "new");
    }
    id = org::AddChildNode(doc, target, org::NodeKind::User, "", {}, props);
  }
  if (id.empty()) return;

  auto next_folded = folded;
  if (dv.ThreadMode()) {
    dv.SetThreadMode(true, id);
  }
  if (inserted_as_sibling && !dv.NarrowRootId().empty() &&
      target == dv.NarrowRootId()) {
    next_folded = dv.MergeFoldedForWiden();
    dv.ClearNarrow();
  }
  dv.OpenNewDraftInline(id, std::move(before), next_folded);
  if (!dv.ViewModel().IsEditing()) {
    if (auto pre_insert = dv.ReleaseDraftUndoBefore()) {
      dv.RecordEdit(std::move(*pre_insert), org::EditKind::InlineEdit,
                    "new draft");
    }
    dv.SetDirty(true);
  }
}

bool LlmBridge::Impl::LaunchCompaction(const std::string& after_node_id,
                                       std::string_view focus_instruction,
                                       const std::string& drop_user_node_id) {
  auto& doc = dv.Doc();
  const org::OrgNode* anchor_node = doc.Find(after_node_id);
  if (!anchor_node) {
    SetNote(TrKey(TextKey::NoteNothingToCompact));
    return false;
  }
  const auto gcfg = global_config_cache.Get();
  const auto cfg_res = llm::ResolveConfig(doc, after_node_id, &gcfg);
  if (!cfg_res.Ok()) {
    SetNote(cfg_res.error);
    return false;
  }
  const std::filesystem::path sdir = dv.SessionDir();
  const std::filesystem::path cwd = dv.EffectiveCwd();
  const llm::ContextResult conv_ctx = llm::BuildContext(
      doc, after_node_id, sdir, cwd, cfg_res.config.merge_leaf_only,
      /*include_org_tools_hint=*/false);
  if (conv_ctx.messages.empty()) {
    SetNote(TrKey(TextKey::NoteNothingToCompact));
    return false;
  }
  llm::ContextResult compact_ctx =
      llm::BuildCompactionRequest(conv_ctx, focus_instruction);

  auto next_folded = dv.SnapshotFoldedNodeIds();
  auto next_body_folded = dv.SnapshotBodyFoldedNodeIds();
  auto next_inner_folds = dv.SnapshotInnerFolds();
  std::vector<std::pair<std::string, std::string>> props = {
      {"STATUS", "running"},
      {"COMPACTED_UP_TO", after_node_id},
      {"PROVIDER", cfg_res.config.provider_name},
      {"MODEL", cfg_res.config.model},
  };
  const bool as_sibling = !anchor_node->parent_id.empty();
  const std::string summary_id =
      as_sibling
          ? org::AddSiblingNode(doc, after_node_id, org::NodeKind::Summary,
                                "THINKING", {}, props)
          : org::AddChildNode(doc, after_node_id, org::NodeKind::Summary,
                              "THINKING", {}, props);
  if (summary_id.empty()) return false;

  dv.SetDirty(true);
  dv.LoadIntoView(false, next_folded);
  if (!dv.ThreadMode()) {
    dv.ApplyFoldSets(next_folded, next_body_folded);
    dv.RestoreInnerFolds(next_inner_folds, {});
  }
  dv.JumpToNode(summary_id);

  llm::RunRequest req;
  req.assistant_node_id = summary_id;
  req.target_node_id = after_node_id;
  req.config = cfg_res.config;
  req.context = std::move(compact_ctx);
  req.doc_snapshot = std::make_shared<const org::OrgDocument>(doc);
  req.session_path = dv.Options().file_path;
  req.workspace_dir = cwd.empty() ? sdir : cwd;
  req.generate_title = false;
  req.disable_tools = true;
  req.record_tool_artifacts = false;
  req.require_tool_approval = false;
  if (llm_runner.StartRun(std::move(req))) {
    active_run_targets[summary_id] = after_node_id;
    active_compactions[summary_id] = {after_node_id, drop_user_node_id};
    SetNote(TrKey(TextKey::NoteCompacting));
    return true;
  }
  org::DeleteSubtree(doc, summary_id);
  dv.LoadIntoView(false, next_folded);
  return false;
}

void LlmBridge::Impl::LaunchFrom(const std::string& start_id,
                                 const LlmLaunchOptions& lopt) {
  auto& doc = dv.Doc();
  const org::OrgNode* cur = doc.Find(start_id);
  std::unordered_set<std::string_view> seen;
  while (cur && cur->kind == org::NodeKind::Raw && !cur->parent_id.empty() &&
         seen.insert(cur->id).second) {
    cur = doc.Find(cur->parent_id);
  }
  if (!cur || (cur->kind != org::NodeKind::User &&
               cur->kind != org::NodeKind::Merge)) {
    util::Log().debug("llm launch rejected start_id='{}' kind={}", start_id,
                      cur ? static_cast<int>(cur->kind) : -1);
    SetNote(TrKey(TextKey::NoteSelectUserOrMerge));
    return;
  }
  const ResolvedTurnMode base_mode = ResolveTurnMode(cur);
  bool turn_plan_mode = base_mode.plan_mode;
  bool turn_dangerous_mode = base_mode.dangerous_mode;

  std::string triggered_skill_prompt;
  std::string skill_profile_override;
  bool mutated_before_launch = false;
  if (cur->kind == org::NodeKind::User && lopt.scheduled_run_stamp.empty()) {
    const std::string_view raw_prompt =
        cur->body.empty() ? std::string_view(cur->title)
                          : std::string_view(cur->body);
    if (const auto cmd = llm::ParseLeadingSlashCommand(raw_prompt)) {
      const std::string& cname = cmd->first;
      const std::string& crest = cmd->second;
      if (util::EqualsIgnoreCaseAscii(cname, "compact")) {
        const std::string prev_id = org::ContextParentId(doc, cur->id);
        LaunchCompaction(prev_id, crest, cur->id);
        return;
      }
      if (util::EqualsIgnoreCaseAscii(cname, "clear-thread")) {
        org::UpsertNodeProperties(doc, cur->id, {{"THREAD", "new"}});
        dv.SetDirty(true);
        mutated_before_launch = true;
        cur = doc.Find(cur->id);
      }
      const std::filesystem::path ws_for_skills =
          dv.EffectiveCwd().empty() ? dv.SessionDir() : dv.EffectiveCwd();
      for (const auto& sk : llm::DiscoverSkills(ws_for_skills)) {
        if (util::EqualsIgnoreCaseAscii(sk.name, cname)) {
          if (util::EqualsIgnoreCaseAscii(sk.mode, "plan")) {
            turn_plan_mode = true;
            turn_dangerous_mode = false;
          } else if (util::EqualsIgnoreCaseAscii(sk.mode, "dangerous") &&
                     !sk.from_workspace && !turn_plan_mode) {
            turn_dangerous_mode = true;
          }
          if (!sk.profile.empty()) {
            skill_profile_override = sk.profile;
          }
          if (!sk.body.empty()) {
            triggered_skill_prompt = "<skill name=\"" + sk.name + "\">\n" +
                                     sk.body + "\n</skill>";
          }
          break;
        }
      }
    }
  }

  const std::string target_id = cur->id;
  const auto gcfg = global_config_cache.Get();
  if (!skill_profile_override.empty() &&
      gcfg.FindProfile(skill_profile_override)) {
    org::UpsertNodeProperties(doc, target_id,
                              {{"PROFILE", skill_profile_override}});
    dv.SetDirty(true);
    mutated_before_launch = true;
  }
  auto reload_if_mutated = [&]() {
    if (mutated_before_launch) {
      dv.LoadIntoView(false, dv.SnapshotFoldedNodeIds());
    }
  };
  const auto cfg_res = llm::ResolveConfig(doc, target_id, &gcfg);
  if (!cfg_res.Ok()) {
    reload_if_mutated();
    util::Log().warn("llm config error target_id='{}' err='{}'", target_id,
                     cfg_res.error);
    SetNote(cfg_res.error);
    return;
  }

  const std::filesystem::path sdir = dv.SessionDir();
  const std::filesystem::path cwd = dv.EffectiveCwd();
  const std::filesystem::path ws_dir = cwd.empty() ? sdir : cwd;
  const std::string extra_sys =
      BuildExtraSystemPrompt(ws_dir, triggered_skill_prompt);
  llm::ContextResult ctx = llm::BuildContext(
      doc, target_id, sdir, cwd, cfg_res.config.merge_leaf_only,
      /*include_org_tools_hint=*/true, extra_sys);
  if (ctx.messages.empty()) {
    reload_if_mutated();
    util::Log().warn("llm launch rejected target_id='{}': empty prompt",
                     target_id);
    SetNote(TrKey(TextKey::NoteEmptyPrompt));
    return;
  }
  util::Log().info(
      "llm launch target_id='{}' provider='{}' model='{}' base_url='{}' "
      "has_key_cmd={} msgs={} sys_bytes={} scheduled={}",
      target_id, cfg_res.config.provider_name, cfg_res.config.model,
      cfg_res.config.base_url, !cfg_res.config.read_api_key_command.empty(),
      ctx.messages.size(), ctx.system_prompt.size(),
      !lopt.scheduled_run_stamp.empty());
  auto doc_snapshot = std::make_shared<const org::OrgDocument>(doc);

  const auto prev_anchor = dv.CaptureCursorAnchor();
  auto next_folded = dv.SnapshotFoldedNodeIds();
  auto next_body_folded = dv.SnapshotBodyFoldedNodeIds();
  auto next_inner_folds = dv.SnapshotInnerFolds();

  const org::OrgNode* target_node = doc.Find(target_id);
  const bool insert_as_sibling =
      !lopt.force_child && target_node && !target_node->parent_id.empty() &&
      !org::HasFollowingDialogueSibling(doc, target_id);
  std::vector<std::pair<std::string, std::string>> props = {
      {"STATUS", "running"},
      {"PROVIDER", cfg_res.config.provider_name},
      {"MODEL", cfg_res.config.model},
  };
  if (!lopt.scheduled_run_stamp.empty()) {
    props.emplace_back("SCHEDULED_RUN", lopt.scheduled_run_stamp);
  }
  std::string assistant_id;
  if (insert_as_sibling) {
    assistant_id = org::AddSiblingNode(
        doc, target_id, org::NodeKind::Assistant, "THINKING", {}, props);
  } else {
    if (org::HasDialogueChild(doc, target_id)) {
      props.emplace_back("THREAD", "new");
    }
    assistant_id = org::AddChildNode(doc, target_id, org::NodeKind::Assistant,
                                     "THINKING", {}, props);
  }
  if (assistant_id.empty()) {
    SetNote("failed to create assistant node");
    return;
  }
  if (!lopt.preserve_cursor && dv.ThreadMode()) {
    dv.SetThreadMode(true, assistant_id);
  }
  if (!lopt.preserve_cursor && insert_as_sibling &&
      !dv.NarrowRootId().empty() && target_id == dv.NarrowRootId()) {
    next_folded = dv.MergeFoldedForWiden();
    dv.ClearNarrow();
  }
  dv.SetDirty(true);
  dv.LoadIntoView(false, next_folded);
  if (lopt.preserve_cursor) {
    if (!dv.ThreadMode()) {
      dv.ApplyFoldSets(next_folded, next_body_folded);
      dv.RestoreInnerFolds(next_inner_folds, {});
    }
    dv.RestoreCursorAnchor(prev_anchor);
  } else {
    dv.JumpToNode(assistant_id);
  }

  llm::RunRequest req;
  req.assistant_node_id = assistant_id;
  req.target_node_id = target_id;
  req.config = cfg_res.config;
  req.context = std::move(ctx);
  req.doc_snapshot = std::move(doc_snapshot);
  req.session_path = dv.Options().file_path;
  req.workspace_dir = ws_dir;
  req.generate_title = true;
  req.plan_mode = turn_plan_mode;
  req.record_tool_artifacts = false;
  req.require_tool_approval = true;
  req.tool_approval_mode = lopt.tool_mode;
  if (!turn_plan_mode && turn_dangerous_mode &&
      req.tool_approval_mode == llm::ToolApprovalMode::Ask) {
    req.tool_approval_mode = llm::ToolApprovalMode::Auto;
  }
  req.policy = llm::PolicyEngine::FromGlobalConfig(gcfg);
  req.hooks = util::ParseHooksFromConfig(gcfg);
  if (llm_runner.StartRun(std::move(req))) {
    active_run_targets[assistant_id] = target_id;
  } else {
    org::DeleteSubtree(doc, assistant_id);
    if (!lopt.preserve_cursor && dv.ThreadMode() &&
        dv.ThreadRootTarget() == assistant_id) {
      dv.SetThreadMode(true, target_id);
    }
    dv.SyncDirtyWithDisk();
    dv.LoadIntoView(false, next_folded);
    if (lopt.preserve_cursor) {
      if (!dv.ThreadMode()) {
        dv.ApplyFoldSets(next_folded, next_body_folded);
        dv.RestoreInnerFolds(next_inner_folds, {});
      }
      dv.RestoreCursorAnchor(prev_anchor);
    } else {
      dv.JumpToNode(target_id);
    }
    SetNote("failed to start llm run");
  }
}

bool LlmBridge::Impl::CancelAtCursor() {
  if (llm_runner.ActiveCount() == 0) {
    return false;
  }
  auto cancel_for_target = [&](std::string_view node_id) -> bool {
    if (llm_runner.Cancel(node_id)) {
      return true;
    }
    for (const auto& [asst_id, tgt_id] : active_run_targets) {
      if (tgt_id == node_id && llm_runner.Cancel(asst_id)) {
        return true;
      }
    }
    return false;
  };
  auto& doc = dv.Doc();
  const std::string cur_id = dv.ActiveNodeId();
  if (const org::OrgNode* cur = doc.Find(cur_id)) {
    if (cancel_for_target(cur->id)) {
      SetNote(TrKey(TextKey::NoteCancelling));
      return true;
    }
    std::unordered_set<std::string_view> seen;
    const org::OrgNode* p = cur;
    while (p &&
           (p->kind == org::NodeKind::Step || p->kind == org::NodeKind::Tool ||
            p->kind == org::NodeKind::Raw) &&
           !p->parent_id.empty() && seen.insert(p->id).second) {
      p = doc.Find(p->parent_id);
      if (p && cancel_for_target(p->id)) {
        SetNote(TrKey(TextKey::NoteCancelling));
        return true;
      }
    }
    for (auto it = cur->children.rbegin(); it != cur->children.rend(); ++it) {
      if (llm_runner.Cancel(*it)) {
        SetNote(TrKey(TextKey::NoteCancelling));
        return true;
      }
    }
  }
  if (llm_runner.CancelOnlyActive()) {
    SetNote(TrKey(TextKey::NoteCancelling));
    return true;
  }
  SetNote(TrKey(TextKey::NoteMultipleRunsCancelHint));
  return true;
}

LlmBridge::LlmBridge(DocViewController& doc_view, LlmBridgeHost host)
    : impl_(std::make_unique<Impl>(doc_view, std::move(host))) {}

LlmBridge::~LlmBridge() = default;
LlmBridge::LlmBridge(LlmBridge&&) noexcept = default;
LlmBridge& LlmBridge::operator=(LlmBridge&&) noexcept = default;

llm::GlobalConfig LlmBridge::GetGlobalConfig() {
  return impl_->global_config_cache.Get();
}
size_t LlmBridge::ActiveCount() const noexcept {
  return impl_ ? impl_->llm_runner.ActiveCount() : 0;
}
bool LlmBridge::IsRunning(std::string_view assistant_node_id) const {
  return impl_ && impl_->llm_runner.IsRunning(assistant_node_id);
}
bool LlmBridge::PlanMode() const noexcept { return impl_ && impl_->plan_mode; }
void LlmBridge::SetPlanMode(bool enabled) {
  if (!impl_) return;
  impl_->plan_mode = enabled;
  if (enabled) {
    impl_->dangerous_mode = false;
  }
  impl_->SyncCachedTurnMode();
}
void LlmBridge::TogglePlanMode() {
  if (impl_) SetPlanMode(!impl_->plan_mode);
}
bool LlmBridge::DangerousMode() const noexcept {
  return impl_ && impl_->dangerous_mode;
}
void LlmBridge::SetDangerousMode(bool enabled) {
  if (!impl_) return;
  impl_->dangerous_mode = enabled;
  if (enabled) {
    impl_->plan_mode = false;
  }
  impl_->SyncCachedTurnMode();
}
void LlmBridge::ToggleDangerousMode() {
  if (impl_) SetDangerousMode(!impl_->dangerous_mode);
}
bool LlmBridge::EffectivePlanMode() const noexcept {
  return impl_ && (impl_->plan_mode || impl_->cached_turn_mode.plan_mode);
}
bool LlmBridge::EffectiveDangerousMode() const noexcept {
  return impl_ && !EffectivePlanMode() &&
         (impl_->dangerous_mode || impl_->cached_turn_mode.dangerous_mode);
}

void LlmBridge::StartNewUserDraft(bool as_branch) {
  impl_->StartNewUserDraft(as_branch);
}
bool LlmBridge::LaunchCompaction(const std::string& after_node_id,
                                 std::string_view focus_instruction,
                                 const std::string& drop_user_node_id) {
  return impl_->LaunchCompaction(after_node_id, focus_instruction,
                                 drop_user_node_id);
}
void LlmBridge::LaunchFrom(const std::string& start_id,
                           const LlmLaunchOptions& options) {
  impl_->LaunchFrom(start_id, options);
}
bool LlmBridge::CancelAtCursor() { return impl_->CancelAtCursor(); }
bool LlmBridge::CancelRun(const std::string& assistant_node_id) {
  return impl_->llm_runner.Cancel(assistant_node_id);
}

void LlmBridge::DrainUpdates(bool allow_mutate) {
  impl_->DrainUpdates(allow_mutate);
}
void LlmBridge::DrainOrgMutations(bool allow_mutate) {
  impl_->DrainOrgMutations(allow_mutate);
}
void LlmBridge::DrainSubagentSpawns(bool allow_mutate) {
  impl_->DrainSubagentSpawns(allow_mutate);
}
void LlmBridge::DrainDueSchedules(bool allow_trigger) {
  impl_->DrainDueSchedules(allow_trigger);
}

std::optional<llm::ApprovalRequest> LlmBridge::PendingApproval() {
  return impl_->llm_runner.PendingApproval();
}
void LlmBridge::ResolveApproval(uint64_t request_id,
                                llm::ApprovalDecision decision) {
  impl_->llm_runner.ResolveApproval(request_id, decision);
}

std::optional<llm::QuestionRequest> LlmBridge::PendingQuestion() {
  return impl_->llm_runner.PendingQuestion();
}
void LlmBridge::ResolveQuestion(uint64_t request_id,
                                llm::QuestionAnswer answer) {
  impl_->llm_runner.ResolveQuestion(request_id, std::move(answer));
}

void LlmBridge::RefreshFooterBadges() {
  if (impl_) impl_->RefreshFooterBadges();
}
const std::string& LlmBridge::ContextFooterBadge() const noexcept {
  static const std::string kEmpty;
  return impl_ ? impl_->cached_ctx_badge : kEmpty;
}
const std::string& LlmBridge::ScheduleFooterBadge() const noexcept {
  static const std::string kEmpty;
  return impl_ ? impl_->cached_sched_badge : kEmpty;
}
void LlmBridge::InvalidateFooterCache() noexcept {
  if (!impl_) return;
  impl_->cached_ctx_rev = 0;
  impl_->cached_ctx_ts = {};
  impl_->cached_sched_rev = 0;
  impl_->cached_sched_bucket = -1;
}

void LlmBridge::Shutdown() {
  if (impl_) impl_->Shutdown();
}

}  // namespace orgness::ui
