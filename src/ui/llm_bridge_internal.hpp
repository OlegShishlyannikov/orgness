#pragma once

#include "ui/llm_bridge.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace orgness::ui {

struct ActiveCompactionInfo {
  std::string compacted_up_to;
  std::string drop_user_node_id;
};

struct ResolvedTurnMode {
  bool plan_mode = false;
  bool dangerous_mode = false;
};

struct LlmBridge::Impl {
  DocViewController& dv;
  LlmBridgeHost host;

  llm::GlobalConfigCache global_config_cache;
  llm::RunManager llm_runner;

  bool plan_mode = false;
  bool dangerous_mode = false;
  bool shut_down = false;
  ResolvedTurnMode cached_turn_mode{};
  std::unordered_map<std::string, std::string> active_run_targets;
  std::unordered_map<std::string, ActiveCompactionInfo> active_compactions;
  std::unordered_map<std::string, uint64_t> active_subagent_calls;
  std::unordered_map<std::string, std::vector<llm::CompletedStep>>
      deferred_tool_steps;

  // Footer badge caches.
  uint64_t cached_ctx_rev = 0;
  std::string cached_ctx_node;
  std::string cached_ctx_badge;
  std::chrono::steady_clock::time_point cached_ctx_ts{};

  uint64_t cached_sched_rev = 0;
  Lang cached_sched_lang = Lang::En;
  int64_t cached_sched_bucket = -1;
  std::string cached_sched_badge;

  Impl(DocViewController& doc_view, LlmBridgeHost h)
      : dv(doc_view),
        host(std::move(h)),
        llm_runner([this] {
          if (host.on_wakeup) host.on_wakeup();
        }) {
    llm_runner.SetGlobalConfigGetter(
        [this]() { return global_config_cache.Get(); });
  }

  ~Impl() { Shutdown(); }

  void Shutdown();

  Lang CurrentLang() const {
    return host.current_lang ? host.current_lang() : Lang::En;
  }

  std::string TrKey(TextKey k) const {
    return host.tr ? host.tr(k) : std::string(Tr(CurrentLang(), k));
  }

  void SetNote(std::string note) const {
    if (host.set_note) {
      host.set_note(std::move(note));
    }
  }

  void ResyncScheduler() const {
    if (host.on_resync_scheduler) {
      host.on_resync_scheduler();
    }
  }

  // Launch & user turn helpers (llm_bridge.cpp).
  ResolvedTurnMode ResolveTurnMode(const org::OrgNode* cur) const;
  void SyncCachedTurnMode();
  std::string BuildExtraSystemPrompt(
      const std::filesystem::path& ws_dir,
      std::string_view triggered_skill_prompt) const;
  void StartNewUserDraft(bool as_branch);
  bool LaunchCompaction(const std::string& after_node_id,
                        std::string_view focus_instruction,
                        const std::string& drop_user_node_id);
  void LaunchFrom(const std::string& start_id, const LlmLaunchOptions& lopt);
  bool CancelAtCursor();

  // Background queue drains (llm_bridge_drain.cpp).
  void AppendPersistedTools(const std::string& assistant_id,
                            const std::vector<llm::CompletedStep>& steps,
                            std::unordered_set<std::string>& folded_set);
  void HandleStreamingUpdate(const llm::RunUpdate& u);
  void HandleFinalState(const llm::RunUpdate& u, const org::OrgNode& existing);
  void TryAutoCompact(const std::string& assistant_node_id,
                      const llm::RunFinal& fin);
  void DrainUpdates(bool allow_mutate);
  void DrainOrgMutations(bool allow_mutate);
  void DrainSubagentSpawns(bool allow_mutate);

  // Scheduler & footer badges (llm_bridge_schedule.cpp).
  void DrainDueSchedules(bool allow_trigger);
  void RefreshContextFooterBadge();
  void RefreshScheduleFooterBadge();
  void RefreshFooterBadges();
};

}  // namespace orgness::ui
