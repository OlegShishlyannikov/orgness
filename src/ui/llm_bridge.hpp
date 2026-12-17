#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "llm/config.hpp"
#include "llm/global_config.hpp"
#include "llm/runner.hpp"
#include "ui/doc_view_controller.hpp"
#include "ui/i18n.hpp"

namespace orgness::ui {

struct LlmLaunchOptions {
  bool force_child = false;
  bool preserve_cursor = false;
  llm::ToolApprovalMode tool_mode = llm::ToolApprovalMode::Ask;
  std::string scheduled_run_stamp;
};

struct LlmBridgeHost {
  std::function<void()> on_wakeup;
  std::function<std::string(TextKey)> tr;
  std::function<Lang()> current_lang;
  std::function<void(std::string)> set_note;
  std::function<void()> on_resync_scheduler;
};

// PIMPL bridge between DocViewController and llm::RunManager / GlobalConfigCache.
// Owns run tracking, compaction, subagent spawning, due-schedule execution,
// approval/question handoffs, and dirty-cached footer badge computation.
class LlmBridge {
 public:
  LlmBridge(DocViewController& doc_view, LlmBridgeHost host);
  ~LlmBridge();

  LlmBridge(const LlmBridge&) = delete;
  LlmBridge& operator=(const LlmBridge&) = delete;
  LlmBridge(LlmBridge&&) noexcept;
  LlmBridge& operator=(LlmBridge&&) noexcept;

  [[nodiscard]] llm::GlobalConfig GetGlobalConfig();
  [[nodiscard]] size_t ActiveCount() const noexcept;
  [[nodiscard]] bool IsRunning(std::string_view assistant_node_id) const;
  [[nodiscard]] bool PlanMode() const noexcept;
  void SetPlanMode(bool enabled);
  void TogglePlanMode();
  [[nodiscard]] bool DangerousMode() const noexcept;
  void SetDangerousMode(bool enabled);
  void ToggleDangerousMode();
  [[nodiscard]] bool EffectivePlanMode() const noexcept;
  [[nodiscard]] bool EffectiveDangerousMode() const noexcept;

  // Draft & run launchers.
  void StartNewUserDraft(bool as_branch);
  bool LaunchCompaction(const std::string& after_node_id,
                        std::string_view focus_instruction,
                        const std::string& drop_user_node_id);
  void LaunchFrom(const std::string& start_id,
                  const LlmLaunchOptions& options = {});
  bool CancelAtCursor();
  bool CancelRun(const std::string& assistant_node_id);

  // Background queue drains (invoked strictly from Event::Custom / post-edit,
  // never from Render()).
  void DrainUpdates(bool allow_mutate);
  void DrainOrgMutations(bool allow_mutate);
  void DrainSubagentSpawns(bool allow_mutate);
  void DrainDueSchedules(bool allow_trigger);

  // Pending interactive prompts from worker threads.
  [[nodiscard]] std::optional<llm::ApprovalRequest> PendingApproval();
  void ResolveApproval(uint64_t request_id, llm::ApprovalDecision decision);

  [[nodiscard]] std::optional<llm::QuestionRequest> PendingQuestion();
  void ResolveQuestion(uint64_t request_id, llm::QuestionAnswer answer);

  // Dirty-cached footer badges: refreshed outside Render() via
  // RefreshFooterBadges() and read in O(1) as pure const accessors inside
  // Render().
  void RefreshFooterBadges();
  [[nodiscard]] const std::string& ContextFooterBadge() const noexcept;
  [[nodiscard]] const std::string& ScheduleFooterBadge() const noexcept;
  void InvalidateFooterCache() noexcept;

  void Shutdown();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace orgness::ui
