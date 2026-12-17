#include "llm/runner.hpp"
#include "llm/runner_internal.hpp"
#include "llm/instructions.hpp"
#include "llm/web_tools.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <utility>

namespace orgness::llm {

namespace {

void AppendPrefixedPreview(std::string_view text,
                           std::string_view prefix,
                           size_t max_lines,
                           std::vector<std::string>& out) {
  size_t pos = 0;
  size_t added = 0;
  while (pos <= text.size() && added < max_lines) {
    const size_t nl = text.find('\n', pos);
    const bool eof = (nl == std::string_view::npos);
    std::string_view line =
        eof ? text.substr(pos) : text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    std::string row(prefix);
    row += util::TruncateUtf8Prefix(line, 160);
    if (line.size() > 160) {
      row += "…";
    }
    out.push_back(std::move(row));
    ++added;
    if (eof) {
      return;
    }
    pos = nl + 1;
  }
  if (pos <= text.size()) {
    out.push_back(std::string(prefix) + "…");
  }
}

}  // namespace

namespace detail {

ApprovalRequest BuildApprovalRequest(
    uint64_t id,
    const std::string& assistant_id,
    const ToolCall& tc,
    const std::filesystem::path& workspace_dir) {
  ApprovalRequest req;
  req.id = id;
  req.assistant_node_id = assistant_id;
  req.tool_name = tc.name;
  req.workspace_dir = workspace_dir.string();
  constexpr size_t kMaxApprovalArgsBytes = 256u * 1024u;
  if (tc.arguments_json.size() <= kMaxApprovalArgsBytes) {
    req.arguments_json = tc.arguments_json;
  } else {
    req.arguments_json =
        util::TruncateUtf8Prefix(tc.arguments_json, kMaxApprovalArgsBytes) +
        "\n... [truncated, " + std::to_string(tc.arguments_json.size()) +
        " bytes total]";
  }
  const nlohmann::json args =
      tc.arguments_json.empty()
          ? nlohmann::json::object()
          : nlohmann::json::parse(tc.arguments_json, nullptr, false);
  if (args.is_object()) {
    if ((tc.name == "run_command" || tc.name == "read_secret") &&
        args.contains("command") && args["command"].is_string()) {
      const std::string& cmd = args["command"].get_ref<const std::string&>();
      req.summary = util::TruncateUtf8Prefix(cmd, 60);
      AppendPrefixedPreview(cmd, "$ ", 6, req.preview_lines);
      if (args.contains("timeout_sec") &&
          args["timeout_sec"].is_number_integer()) {
        req.preview_lines.push_back(
            "timeout: " + std::to_string(args["timeout_sec"].get<int>()) + "s");
      }
      return req;
    }
    if (tc.name == "edit_file" && args.contains("path") &&
        args["path"].is_string()) {
      req.summary = args["path"].get<std::string>();
      if (args.contains("replace_all") && args["replace_all"].is_boolean() &&
          args["replace_all"].get<bool>()) {
        req.preview_lines.push_back("(replace_all = true)");
      }
      if (args.contains("old_string") && args["old_string"].is_string()) {
        AppendPrefixedPreview(args["old_string"].get_ref<const std::string&>(),
                              "- ", 5, req.preview_lines);
      }
      if (args.contains("new_string") && args["new_string"].is_string()) {
        AppendPrefixedPreview(args["new_string"].get_ref<const std::string&>(),
                              "+ ", 5, req.preview_lines);
      }
      return req;
    }
    if (tc.name == "write_file" && args.contains("path") &&
        args["path"].is_string()) {
      req.summary = args["path"].get<std::string>();
      if (args.contains("content") && args["content"].is_string()) {
        const std::string& c = args["content"].get_ref<const std::string&>();
        req.preview_lines.push_back(std::to_string(c.size()) + " bytes");
        AppendPrefixedPreview(c, "+ ", 8, req.preview_lines);
      }
      return req;
    }
    auto get_str = [&](const char* key, std::string fallback) -> std::string {
      return (args.contains(key) && args[key].is_string())
                 ? args[key].get<std::string>()
                 : std::move(fallback);
    };
    if (tc.name == "org_schedule") {
      req.summary = get_str("node_id", "current");
    } else if (tc.name == "org_add_todo") {
      req.summary = get_str("title", "TODO");
    } else if (tc.name == "org_set_status") {
      req.summary = get_str("node_id", {}) + " -> " + get_str("keyword", {});
    } else if (tc.name == "bg_stop") {
      req.summary = get_str("id", {});
    }
    AppendPrefixedPreview(args.dump(2), "", 8, req.preview_lines);
  } else {
    AppendPrefixedPreview(tc.arguments_json, "", 8, req.preview_lines);
  }
  return req;
}

}  // namespace detail

RunManager::RunManager(std::function<void()> on_wakeup,
                       ProviderFactory provider_factory)
    : on_wakeup_(std::move(on_wakeup)),
      provider_factory_(provider_factory ? std::move(provider_factory)
                                         : ProviderFactory(MakeProvider)) {
  RegisterReadOnlyOrgTools(tools_);
  RegisterInteractiveAndOrgMutationTools(tools_);
  RegisterFileTools(tools_);
  RegisterMemoryTools(tools_);
  RegisterBgProcessTools(tools_, &bg_processes_);
  RegisterWebTools(tools_, &secret_cache_,
                   [this]() { return GetGlobalConfig(); });
  RegisterSubagentTools(tools_);
}

RunManager::~RunManager() {
  CancelAllAndJoin();
  bg_processes_.StopAll();
  mcp_manager_.ShutdownAll();
}

void RunManager::SyncMcpTools(const GlobalConfig& cfg,
                              std::vector<std::string>* errors_out) {
  mcp_manager_.SyncFromConfig(cfg, tools_, &secret_cache_, errors_out);
}

void RunManager::SetGlobalConfigGetter(std::function<GlobalConfig()> getter) {
  const std::lock_guard<std::mutex> lock(cfg_getter_mu_);
  get_global_config_ = std::move(getter);
}

GlobalConfig RunManager::GetGlobalConfig() {
  std::function<GlobalConfig()> getter;
  {
    const std::lock_guard<std::mutex> lock(cfg_getter_mu_);
    getter = get_global_config_;
  }
  if (getter) {
    return getter();
  }
  return LoadGlobalConfig();
}

bool RunManager::StartRun(RunRequest req) {
  if (req.assistant_node_id.empty() || active_.contains(req.assistant_node_id)) {
    return false;
  }
  auto run = std::make_unique<ActiveRun>();
  run->assistant_node_id = req.assistant_node_id;
  run->parent_run_id = req.parent_run_id;
  if (!req.parent_run_id.empty()) {
    if (const auto pit = active_.find(req.parent_run_id);
        pit != active_.end() && pit->second && pit->second->scrubber) {
      run->scrubber = pit->second->scrubber;
    }
  }
  if (!run->scrubber) {
    run->scrubber = std::make_shared<detail::RunSecretScrubber>();
  }
  ActiveRun* raw = run.get();
  const std::string key = req.assistant_node_id;
  active_.emplace(key, std::move(run));
  try {
    raw->worker = std::thread([this, raw, r = std::move(req)]() mutable {
      WorkerMain(raw, std::move(r));
    });
  } catch (...) {
    active_.erase(key);
    throw;
  }
  return true;
}

void RunManager::Notify(ActiveRun* run, bool immediate) {
  if (!on_wakeup_) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  bool should_fire = immediate;
  {
    const std::lock_guard<std::mutex> lock(run->mu);
    if (!immediate && (now - run->last_wakeup) >= detail::kStreamThrottle) {
      should_fire = true;
    }
    if (should_fire) {
      run->last_wakeup = now;
    }
  }
  if (should_fire) {
    on_wakeup_();
  }
}

void RunManager::WakeAllWaiters() {
  {
    const std::lock_guard<std::mutex> lock(approval_mu_);
  }
  approval_cv_.notify_all();
  {
    const std::lock_guard<std::mutex> lock(question_mu_);
  }
  question_cv_.notify_all();
  {
    const std::lock_guard<std::mutex> lock(org_mut_mu_);
  }
  org_mut_cv_.notify_all();
  {
    const std::lock_guard<std::mutex> lock(subagent_mu_);
  }
  subagent_cv_.notify_all();
}

bool RunManager::RequestApproval(ActiveRun* run,
                                 const ToolCall& tc,
                                 std::string_view suggested_pattern,
                                 const std::filesystem::path& workspace_dir,
                                 const std::vector<util::HookSpec>& hooks,
                                 const std::function<bool()>& is_cancelled) {
  std::shared_ptr<PendingApprovalEntry> entry;
  {
    const std::lock_guard<std::mutex> lock(approval_mu_);
    entry = std::make_shared<PendingApprovalEntry>();
    entry->request = detail::BuildApprovalRequest(
        next_approval_id_++, run->assistant_node_id, tc, workspace_dir);
    entry->request.suggested_pattern =
        suggested_pattern.empty() ? tc.name : std::string(suggested_pattern);
    if (run->scrubber) {
      entry->request.summary =
          run->scrubber->Scrub(std::move(entry->request.summary));
      entry->request.arguments_json =
          run->scrubber->Scrub(std::move(entry->request.arguments_json));
      entry->request.suggested_pattern =
          run->scrubber->Scrub(std::move(entry->request.suggested_pattern));
      for (auto& line : entry->request.preview_lines) {
        line = run->scrubber->Scrub(std::move(line));
      }
    }
    approval_queue_.push_back(entry);
  }
  if (!hooks.empty()) {
    const std::string safe_summary =
        run->scrubber ? run->scrubber->Scrub(entry->request.summary)
                      : entry->request.summary;
    const nlohmann::json payload = {
        {"event", "on_approval"},
        {"assistant_node_id", run->assistant_node_id},
        {"tool", tc.name},
        {"summary", safe_summary},
        {"workspace", workspace_dir.string()},
    };
    (void)util::RunHooks(hooks, "on_approval", payload,
                         {{"ORGNESS_TOOL", tc.name},
                          {"ORGNESS_WORKSPACE", workspace_dir.string()},
                          {"ORGNESS_NODE_ID", run->assistant_node_id}});
  }
  {
    const std::lock_guard<std::mutex> lock(run->mu);
    run->waiting_approval = true;
    run->live_dirty = true;
  }
  Notify(run, /*immediate=*/true);

  bool approved = false;
  {
    std::unique_lock<std::mutex> lock(approval_mu_);
    approval_cv_.wait(lock, [&]() { return entry->decided || is_cancelled(); });
    if (entry->decided) {
      approved = entry->approved;
    } else {
      entry->cancelled = true;
      auto it = std::find(approval_queue_.begin(), approval_queue_.end(), entry);
      if (it != approval_queue_.end()) {
        approval_queue_.erase(it);
      }
    }
  }
  {
    const std::lock_guard<std::mutex> lock(run->mu);
    run->waiting_approval = false;
    run->live_dirty = true;
  }
  Notify(run, /*immediate=*/true);
  return approved;
}

std::optional<ApprovalRequest> RunManager::PendingApproval() {
  const std::lock_guard<std::mutex> lock(approval_mu_);
  while (!approval_queue_.empty() &&
         (approval_queue_.front()->decided ||
          approval_queue_.front()->cancelled)) {
    approval_queue_.pop_front();
  }
  if (approval_queue_.empty()) {
    return std::nullopt;
  }
  return approval_queue_.front()->request;
}

void RunManager::ResolveApproval(uint64_t id, ApprovalDecision decision) {
  {
    const std::lock_guard<std::mutex> lock(approval_mu_);
    for (auto it = approval_queue_.begin(); it != approval_queue_.end(); ++it) {
      if ((*it)->request.id != id) {
        continue;
      }
      (*it)->decided = true;
      (*it)->approved = (decision != ApprovalDecision::Deny);
      if (decision == ApprovalDecision::AllowSession) {
        const std::string tool = (*it)->request.tool_name;
        const std::string pat = (*it)->request.suggested_pattern;
        const bool is_cmd_tool = (tool == "run_command" || tool == "read_secret");
        PolicyRule rule;
        rule.effect = PolicyEffect::Allow;
        rule.tool_glob = tool;
        if (!pat.empty() && (is_cmd_tool || pat != tool)) {
          rule.arg_globs.push_back(pat);
        }
        rule.exact_arg_match =
            (tool == "read_secret") ||
            (is_cmd_tool && !pat.empty() && !pat.ends_with('*'));
        session_policy_rules_.push_back(rule);
        // Auto-approve any other queued requests matching the same tool+pattern.
        for (auto& other : approval_queue_) {
          if (!other->decided && other->request.tool_name == tool &&
              ((!is_cmd_tool && pat == tool) ||
               other->request.suggested_pattern == pat)) {
            other->decided = true;
            other->approved = true;
          }
        }
      }
      approval_queue_.erase(
          std::remove_if(
              approval_queue_.begin(), approval_queue_.end(),
              [](const auto& e) { return e->decided || e->cancelled; }),
          approval_queue_.end());
      break;
    }
  }
  approval_cv_.notify_all();
}

QuestionAnswer RunManager::RequestQuestion(
    ActiveRun* run,
    QuestionRequest req,
    const std::function<bool()>& is_cancelled) {
  std::shared_ptr<PendingQuestionEntry> entry;
  {
    const std::lock_guard<std::mutex> lock(question_mu_);
    entry = std::make_shared<PendingQuestionEntry>();
    req.id = next_question_id_++;
    req.assistant_node_id = run->assistant_node_id;
    if (run->scrubber) {
      req.question = run->scrubber->Scrub(std::move(req.question));
      for (auto& opt : req.options) {
        opt = run->scrubber->Scrub(std::move(opt));
      }
    }
    entry->request = std::move(req);
    question_queue_.push_back(entry);
  }
  {
    const std::lock_guard<std::mutex> lock(run->mu);
    run->waiting_approval = true;
    run->live_dirty = true;
  }
  Notify(run, /*immediate=*/true);

  QuestionAnswer ans;
  {
    std::unique_lock<std::mutex> lock(question_mu_);
    question_cv_.wait(lock,
                      [&]() { return entry->answered || is_cancelled(); });
    if (entry->answered) {
      ans = std::move(entry->answer);
    } else {
      entry->cancelled = true;
      ans.cancelled = true;
      auto it = std::find(question_queue_.begin(), question_queue_.end(), entry);
      if (it != question_queue_.end()) {
        question_queue_.erase(it);
      }
    }
  }
  {
    const std::lock_guard<std::mutex> lock(run->mu);
    run->waiting_approval = false;
    run->live_dirty = true;
  }
  Notify(run, /*immediate=*/true);
  return ans;
}

std::optional<QuestionRequest> RunManager::PendingQuestion() {
  const std::lock_guard<std::mutex> lock(question_mu_);
  while (!question_queue_.empty() &&
         (question_queue_.front()->answered ||
          question_queue_.front()->cancelled)) {
    question_queue_.pop_front();
  }
  if (question_queue_.empty()) {
    return std::nullopt;
  }
  return question_queue_.front()->request;
}

void RunManager::ResolveQuestion(uint64_t id, QuestionAnswer answer) {
  {
    const std::lock_guard<std::mutex> lock(question_mu_);
    for (auto& e : question_queue_) {
      if (e->request.id == id) {
        e->answer = std::move(answer);
        e->answered = true;
        break;
      }
    }
    question_queue_.erase(
        std::remove_if(
            question_queue_.begin(), question_queue_.end(),
            [](const auto& e) { return e->answered || e->cancelled; }),
        question_queue_.end());
  }
  question_cv_.notify_all();
}

ToolOutput RunManager::RequestOrgMutation(
    ActiveRun* run,
    OrgMutationRequest req,
    const std::function<bool()>& is_cancelled) {
  std::shared_ptr<PendingOrgMutationEntry> entry;
  {
    const std::lock_guard<std::mutex> lock(org_mut_mu_);
    entry = std::make_shared<PendingOrgMutationEntry>();
    req.id = next_org_mut_id_++;
    req.assistant_node_id = run->assistant_node_id;
    if (run->scrubber) {
      req.title = run->scrubber->Scrub(std::move(req.title));
      req.body = run->scrubber->Scrub(std::move(req.body));
      req.scheduled = run->scrubber->Scrub(std::move(req.scheduled));
      req.deadline = run->scrubber->Scrub(std::move(req.deadline));
      req.keyword = run->scrubber->Scrub(std::move(req.keyword));
    }
    entry->request = std::move(req);
    org_mut_queue_.push_back(entry);
  }
  Notify(run, /*immediate=*/true);

  ToolOutput out;
  {
    std::unique_lock<std::mutex> lock(org_mut_mu_);
    org_mut_cv_.wait(lock, [&]() { return entry->resolved || is_cancelled(); });
    if (entry->resolved) {
      out = std::move(entry->output);
    } else {
      entry->cancelled = true;
      out = ToolOutput{"cancelled", true, "org_mutation", "", true};
      auto it = std::find(org_mut_queue_.begin(), org_mut_queue_.end(), entry);
      if (it != org_mut_queue_.end()) {
        org_mut_queue_.erase(it);
      }
    }
  }
  return out;
}

std::vector<OrgMutationRequest> RunManager::DrainOrgMutations() {
  std::vector<OrgMutationRequest> out;
  const std::lock_guard<std::mutex> lock(org_mut_mu_);
  for (auto& e : org_mut_queue_) {
    if (!e->dispatched && !e->resolved && !e->cancelled) {
      e->dispatched = true;
      out.push_back(e->request);
    }
  }
  return out;
}

void RunManager::ResolveOrgMutation(uint64_t id, ToolOutput output) {
  {
    const std::lock_guard<std::mutex> lock(org_mut_mu_);
    for (auto& e : org_mut_queue_) {
      if (e->request.id == id) {
        e->output = std::move(output);
        e->resolved = true;
        break;
      }
    }
    org_mut_queue_.erase(
        std::remove_if(
            org_mut_queue_.begin(), org_mut_queue_.end(),
            [](const auto& e) { return e->resolved || e->cancelled; }),
        org_mut_queue_.end());
  }
  org_mut_cv_.notify_all();
}

ToolOutput RunManager::RequestSubagent(
    ActiveRun* run,
    SubagentRequest req,
    const std::function<bool()>& is_cancelled) {
  std::shared_ptr<PendingSubagentEntry> entry;
  {
    const std::lock_guard<std::mutex> lock(subagent_mu_);
    entry = std::make_shared<PendingSubagentEntry>();
    req.id = next_subagent_id_++;
    req.parent_assistant_id = run->assistant_node_id;
    if (run->scrubber) {
      req.role = run->scrubber->Scrub(std::move(req.role));
      req.prompt = run->scrubber->Scrub(std::move(req.prompt));
      req.profile = run->scrubber->Scrub(std::move(req.profile));
    }
    entry->request = std::move(req);
    subagent_queue_.push_back(entry);
  }
  Notify(run, /*immediate=*/true);

  ToolOutput out;
  {
    std::unique_lock<std::mutex> lock(subagent_mu_);
    subagent_cv_.wait(lock,
                      [&]() { return entry->resolved || is_cancelled(); });
    if (entry->resolved) {
      out = std::move(entry->output);
    } else {
      entry->cancelled = true;
      out = ToolOutput{"subagent cancelled", true, "invoke_subagent", "", true};
      auto it = std::find(subagent_queue_.begin(), subagent_queue_.end(), entry);
      if (it != subagent_queue_.end()) {
        subagent_queue_.erase(it);
      }
    }
  }
  return out;
}

std::vector<SubagentRequest> RunManager::DrainSubagentSpawns() {
  std::vector<SubagentRequest> out;
  const std::lock_guard<std::mutex> lock(subagent_mu_);
  for (auto& e : subagent_queue_) {
    if (!e->dispatched && !e->resolved && !e->cancelled) {
      e->dispatched = true;
      out.push_back(e->request);
    }
  }
  return out;
}

void RunManager::ResolveSubagent(uint64_t id, ToolOutput output) {
  {
    const std::lock_guard<std::mutex> lock(subagent_mu_);
    for (auto& e : subagent_queue_) {
      if (e->request.id == id) {
        e->output = std::move(output);
        e->resolved = true;
        break;
      }
    }
    subagent_queue_.erase(
        std::remove_if(
            subagent_queue_.begin(), subagent_queue_.end(),
            [](const auto& e) { return e->resolved || e->cancelled; }),
        subagent_queue_.end());
  }
  subagent_cv_.notify_all();
}

std::vector<RunUpdate> RunManager::DrainUpdates() {
  std::vector<RunUpdate> updates;
  std::vector<std::string> done_keys;
  for (auto& [key, run] : active_) {
    RunUpdate u;
    u.assistant_node_id = key;
    bool emit = false;
    bool finished = false;
    {
      const std::lock_guard<std::mutex> lock(run->mu);
      if (!run->pending_steps.empty()) {
        u.completed_steps.swap(run->pending_steps);
        emit = true;
      }
      if (run->live_dirty) {
        u.has_live = true;
        u.waiting_approval = run->waiting_approval;
        u.live_thinking = run->live_thinking;
        u.live_text = run->live_text;
        u.live_tool_output = run->live_tool_output;
        run->live_dirty = false;
        emit = true;
      }
      if (run->finished && run->final_state.has_value()) {
        u.final_state = std::move(run->final_state);
        run->final_state.reset();
        finished = true;
        emit = true;
      }
    }
    if (emit) {
      updates.push_back(std::move(u));
    }
    if (finished) {
      done_keys.push_back(key);
    }
  }
  for (const auto& key : done_keys) {
    auto it = active_.find(key);
    if (it != active_.end()) {
      if (it->second->worker.joinable()) {
        it->second->worker.join();
      }
      active_.erase(it);
    }
  }
  return updates;
}

bool RunManager::Cancel(std::string_view assistant_node_id) {
  auto it = active_.find(std::string(assistant_node_id));
  if (it == active_.end()) {
    return false;
  }
  std::unordered_set<std::string> targets;
  targets.emplace(assistant_node_id);
  bool added = true;
  while (added) {
    added = false;
    for (const auto& [key, run] : active_) {
      if (!targets.contains(key) && !run->parent_run_id.empty() &&
          targets.contains(run->parent_run_id)) {
        targets.insert(key);
        added = true;
      }
    }
  }
  for (const auto& id : targets) {
    if (auto hit = active_.find(id); hit != active_.end()) {
      hit->second->cancelled.store(true, std::memory_order_release);
    }
  }
  WakeAllWaiters();
  return true;
}

bool RunManager::CancelOnlyActive() {
  if (active_.empty()) {
    return false;
  }
  std::string sole_root;
  for (const auto& [key, run] : active_) {
    if (run->parent_run_id.empty() || !active_.contains(run->parent_run_id)) {
      if (!sole_root.empty()) {
        return false;
      }
      sole_root = key;
    }
  }
  return !sole_root.empty() && Cancel(sole_root);
}

bool RunManager::IsRunning(std::string_view assistant_node_id) const {
  return active_.contains(std::string(assistant_node_id));
}

size_t RunManager::ActiveCount() const {
  return active_.size();
}

void RunManager::CancelAllAndJoin() {
  for (auto& [key, run] : active_) {
    (void)key;
    run->cancelled.store(true, std::memory_order_release);
  }
  WakeAllWaiters();
  for (auto& [key, run] : active_) {
    (void)key;
    if (run->worker.joinable()) {
      run->worker.join();
    }
  }
  active_.clear();
}

}  // namespace orgness::llm
