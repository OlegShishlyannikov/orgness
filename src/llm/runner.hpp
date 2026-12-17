#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "llm/bg_process.hpp"
#include "llm/config.hpp"
#include "llm/context.hpp"
#include "llm/global_config.hpp"
#include "llm/mcp_client.hpp"
#include "llm/policy.hpp"
#include "llm/provider.hpp"
#include "llm/subagents.hpp"
#include "llm/tools.hpp"
#include "llm/types.hpp"
#include "org/document.hpp"
#include "util/hooks.hpp"

namespace orgness::llm {

namespace detail {
class RunSecretScrubber;
}  // namespace detail

enum class ApprovalDecision {
  AllowOnce,
  AllowSession,
  Deny,
};

struct ApprovalRequest {
  uint64_t id = 0;
  std::string assistant_node_id;
  std::string tool_name;
  std::string suggested_pattern;
  std::string summary;
  std::vector<std::string> preview_lines;
  std::string workspace_dir;
  std::string arguments_json;
};

struct RunRequest {
  std::string assistant_node_id;
  std::string target_node_id;
  ResolvedConfig config;
  ContextResult context;
  std::shared_ptr<const org::OrgDocument> doc_snapshot;
  std::filesystem::path session_path;
  std::filesystem::path workspace_dir;
  bool generate_title = true;
  bool disable_tools = false;
  bool plan_mode = false;
  bool record_tool_artifacts = true;
  bool require_tool_approval = false;
  ToolApprovalMode tool_approval_mode = ToolApprovalMode::Ask;
  PolicyEngine policy = {};
  std::vector<util::HookSpec> hooks = {};
  int subagent_depth = 0;
  std::string parent_run_id = {};
};

struct CompletedStep {
  int step_number = 0;
  std::string thinking;
  std::string text;
  std::vector<org::ToolNodeRecord> tools;
};

struct RunFinal {
  org::NodeStatus status = org::NodeStatus::Done;
  std::string title;
  std::string thinking;
  std::string text;
  Usage usage;
  std::string error;
};

struct RunUpdate {
  std::string assistant_node_id;
  bool has_live = false;
  bool waiting_approval = false;
  std::string live_thinking;
  std::string live_text;
  std::string live_tool_output;
  std::vector<CompletedStep> completed_steps;
  std::optional<RunFinal> final_state;
};

class RunManager {
 public:
  explicit RunManager(std::function<void()> on_wakeup,
                      ProviderFactory provider_factory = nullptr);
  ~RunManager();

  RunManager(const RunManager&) = delete;
  RunManager& operator=(const RunManager&) = delete;

  ToolRegistry& Tools() { return tools_; }
  const ToolRegistry& Tools() const { return tools_; }
  BgProcessManager& BgProcesses() { return bg_processes_; }
  McpManager& Mcp() { return mcp_manager_; }
  void SyncMcpTools(const GlobalConfig& cfg,
                    std::vector<std::string>* errors_out = nullptr);
  void SetGlobalConfigGetter(std::function<GlobalConfig()> getter);

  bool StartRun(RunRequest req);
  std::vector<RunUpdate> DrainUpdates();
  std::optional<ApprovalRequest> PendingApproval();
  void ResolveApproval(uint64_t id, ApprovalDecision decision);
  std::optional<QuestionRequest> PendingQuestion();
  void ResolveQuestion(uint64_t id, QuestionAnswer answer);
  std::vector<OrgMutationRequest> DrainOrgMutations();
  void ResolveOrgMutation(uint64_t id, ToolOutput output);
  std::vector<SubagentRequest> DrainSubagentSpawns();
  void ResolveSubagent(uint64_t id, ToolOutput output);
  bool Cancel(std::string_view assistant_node_id);
  bool CancelOnlyActive();
  bool IsRunning(std::string_view assistant_node_id) const;
  size_t ActiveCount() const;
  void CancelAllAndJoin();

 private:
  struct ActiveRun {
    std::string assistant_node_id;
    std::string parent_run_id;
    std::atomic<bool> cancelled{false};
    std::mutex mu;
    bool live_dirty = false;
    bool waiting_approval = false;
    std::string live_thinking;
    std::string live_text;
    std::string live_tool_output;
    std::vector<CompletedStep> pending_steps;
    std::optional<RunFinal> final_state;
    bool finished = false;
    std::chrono::steady_clock::time_point last_wakeup{};
    std::shared_ptr<detail::RunSecretScrubber> scrubber;
    std::thread worker;
  };

  struct PendingApprovalEntry {
    ApprovalRequest request;
    bool decided = false;
    bool approved = false;
    bool cancelled = false;
  };

  struct PendingQuestionEntry {
    QuestionRequest request;
    bool answered = false;
    bool cancelled = false;
    QuestionAnswer answer;
  };

  struct PendingOrgMutationEntry {
    OrgMutationRequest request;
    bool dispatched = false;
    bool resolved = false;
    bool cancelled = false;
    ToolOutput output;
  };

  struct PendingSubagentEntry {
    SubagentRequest request;
    bool dispatched = false;
    bool resolved = false;
    bool cancelled = false;
    ToolOutput output;
  };

  GlobalConfig GetGlobalConfig();
  bool RequestApproval(ActiveRun* run,
                       const ToolCall& tc,
                       std::string_view suggested_pattern,
                       const std::filesystem::path& workspace_dir,
                       const std::vector<util::HookSpec>& hooks,
                       const std::function<bool()>& is_cancelled);
  QuestionAnswer RequestQuestion(ActiveRun* run,
                                 QuestionRequest req,
                                 const std::function<bool()>& is_cancelled);
  ToolOutput RequestOrgMutation(ActiveRun* run,
                                OrgMutationRequest req,
                                const std::function<bool()>& is_cancelled);
  ToolOutput RequestSubagent(ActiveRun* run,
                             SubagentRequest req,
                             const std::function<bool()>& is_cancelled);
  void WorkerMain(ActiveRun* run, RunRequest req);
  void Notify(ActiveRun* run, bool immediate);
  void WakeAllWaiters();

  friend class RunWorker;

  std::function<void()> on_wakeup_;
  ProviderFactory provider_factory_;
  SecretCache secret_cache_;
  std::mutex cfg_getter_mu_;
  std::function<GlobalConfig()> get_global_config_;
  BgProcessManager bg_processes_;
  McpManager mcp_manager_;
  ToolRegistry tools_;
  std::unordered_map<std::string, std::unique_ptr<ActiveRun>> active_;
  std::mutex approval_mu_;
  std::condition_variable approval_cv_;
  uint64_t next_approval_id_ = 1;
  std::deque<std::shared_ptr<PendingApprovalEntry>> approval_queue_;
  std::vector<PolicyRule> session_policy_rules_;
  std::mutex question_mu_;
  std::condition_variable question_cv_;
  uint64_t next_question_id_ = 1;
  std::deque<std::shared_ptr<PendingQuestionEntry>> question_queue_;
  std::mutex org_mut_mu_;
  std::condition_variable org_mut_cv_;
  uint64_t next_org_mut_id_ = 1;
  std::deque<std::shared_ptr<PendingOrgMutationEntry>> org_mut_queue_;
  std::mutex subagent_mu_;
  std::condition_variable subagent_cv_;
  uint64_t next_subagent_id_ = 1;
  std::deque<std::shared_ptr<PendingSubagentEntry>> subagent_queue_;
};

}  // namespace orgness::llm
