#include "ui/llm_bridge_internal.hpp"

#include "llm/context.hpp"
#include "org/schedule.hpp"
#include "ui/platform_io.hpp"
#include "util/hooks.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <format>
#include <optional>

namespace orgness::ui {

namespace {

std::string FormatCompactTokens(int64_t n) {
  if (n >= 1'000'000) {
    return std::format("{:.1f}M", static_cast<double>(n) / 1e6);
  }
  if (n >= 100'000) {
    return std::format("{}k", (n + 500) / 1000);
  }
  if (n >= 1'000) {
    return std::format("{:.1f}k", static_cast<double>(n) / 1e3);
  }
  return std::to_string(n);
}

}  // namespace

void LlmBridge::Impl::DrainDueSchedules(bool allow_trigger) {
  if (!allow_trigger || dv.ExternalConflict()) return;
  auto& doc = dv.Doc();
  const auto now = std::chrono::system_clock::now();
  const auto due_ids = org::CollectDueScheduledNodeIds(doc, now);
  if (due_ids.empty()) return;

  auto target_is_running = [&](std::string_view tid) {
    for (const auto& [aid, target] : active_run_targets) {
      if (target == tid && llm_runner.IsRunning(aid)) return true;
    }
    return false;
  };
  const std::string stamp = org::FormatOrgTimestamp(
      org::MakeLocalTimestamp(now, /*active=*/false, /*has_time=*/true));
  for (const auto& id : due_ids) {
    if (target_is_running(id)) continue;
    const auto gcfg = global_config_cache.Get();
    const auto cfg_res = llm::ResolveConfig(doc, id, &gcfg);
    bool was_repeating = false;
    if (!org::MarkScheduledNodeTriggered(doc, id, now, was_repeating)) {
      continue;
    }
    dv.SetDirty(true);
    util::Log().info("schedule triggered node='{}' repeating={} cfg_ok={}", id,
                     was_repeating, cfg_res.Ok());
    {
      const auto hooks = util::ParseHooksFromConfig(gcfg);
      if (!hooks.empty()) {
        const auto* triggered_node = doc.Find(id);
        const std::string ws_str =
            (dv.EffectiveCwd().empty() ? dv.SessionDir() : dv.EffectiveCwd())
                .string();
        const nlohmann::json payload = {
            {"event", "on_schedule"},
            {"node_id", id},
            {"title", triggered_node ? triggered_node->title : ""},
            {"scheduled_stamp", stamp},
            {"repeating", was_repeating},
            {"workspace", ws_str},
            {"session", dv.Options().file_path.string()},
        };
        (void)util::RunHooks(
            hooks, "on_schedule", payload,
            {{"ORGNESS_NODE_ID", id},
             {"ORGNESS_WORKSPACE", ws_str},
             {"ORGNESS_SESSION", dv.Options().file_path.string()}},
            {}, /*force_async=*/true);
      }
    }
    if (!cfg_res.Ok()) {
      const auto anchor = dv.CaptureCursorAnchor();
      const auto folded = dv.SnapshotFoldedNodeIds();
      const auto body_folded = dv.SnapshotBodyFoldedNodeIds();
      const auto inner_folds = dv.SnapshotInnerFolds();
      dv.LoadIntoView(false, folded);
      if (!dv.ThreadMode()) {
        dv.ApplyFoldSets(folded, body_folded);
        dv.RestoreInnerFolds(inner_folds, {});
      }
      dv.RestoreCursorAnchor(anchor);
      if (!dv.Options().file_path.empty()) {
        dv.SaveDocument(/*force=*/false);
      }
      SetNote("schedule: " + TruncateDisplayCols(cfg_res.error, 70));
      continue;
    }
    if (!dv.Options().file_path.empty()) {
      dv.SaveDocument(/*force=*/false);
    }
    LlmLaunchOptions lopt;
    lopt.force_child = was_repeating;
    lopt.preserve_cursor = true;
    lopt.tool_mode = cfg_res.config.schedule_tools;
    lopt.scheduled_run_stamp = stamp;
    LaunchFrom(id, lopt);
  }
  ResyncScheduler();
}

void LlmBridge::Impl::RefreshContextFooterBadge() {
  const uint64_t rev = dv.DocRevision();
  const std::string cur_id = dv.ActiveNodeId();
  const auto now = std::chrono::steady_clock::now();
  if (rev == cached_ctx_rev && cur_id == cached_ctx_node &&
      cached_ctx_ts != std::chrono::steady_clock::time_point{} &&
      (now - cached_ctx_ts) < std::chrono::seconds(2)) {
    return;
  }
  cached_ctx_rev = rev;
  cached_ctx_node = cur_id;
  cached_ctx_ts = now;
  cached_ctx_badge.clear();

  const auto& doc = dv.Doc();
  if (cur_id.empty() || !doc.Find(cur_id)) {
    return;
  }
  const auto gcfg = global_config_cache.Get();
  const auto cfg_res = llm::ResolveConfig(doc, cur_id, &gcfg);
  const auto m = llm::ComputeBranchContextMetrics(
      doc, cur_id, cfg_res.Ok() ? &cfg_res.config : nullptr);
  const int64_t eff = m.EffectiveContextTokens();
  const bool show_cost = m.cost_usd.has_value() && *m.cost_usd >= 0.0001;
  if (eff <= 0 && !show_cost) {
    return;
  }
  std::string out;
  if (m.context_window > 0 && eff > 0) {
    const int pct = static_cast<int>(
        std::min<int64_t>(999, (eff * 100) / m.context_window));
    out = "ctx " + FormatCompactTokens(eff) + "/" +
          FormatCompactTokens(m.context_window) + " (" + std::to_string(pct) +
          "%)";
  } else if (m.last_input_tokens > 0) {
    out = "ctx " + FormatCompactTokens(eff);
  }
  if (show_cost) {
    const std::string cstr = (*m.cost_usd < 0.01)
                                 ? std::format("${:.4f}", *m.cost_usd)
                                 : std::format("${:.2f}", *m.cost_usd);
    if (!out.empty()) out += " · ";
    out += cstr;
  }
  cached_ctx_badge = std::move(out);
}

void LlmBridge::Impl::RefreshScheduleFooterBadge() {
  const uint64_t rev = dv.DocRevision();
  const Lang lang = CurrentLang();
  const auto now = std::chrono::system_clock::now();
  const int64_t bucket =
      std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch())
          .count() /
      15;
  if (rev == cached_sched_rev && lang == cached_sched_lang &&
      bucket == cached_sched_bucket) {
    return;
  }
  cached_sched_rev = rev;
  cached_sched_lang = lang;
  cached_sched_bucket = bucket;
  cached_sched_badge.clear();

  const auto& doc = dv.Doc();
  const auto soon = now + std::chrono::hours(24);
  std::optional<org::OrgTimestamp> earliest;
  size_t urgent_deadlines = 0;
  org::TraversePreOrder(doc, [&](const org::OrgNode& n) {
    if (org::IsNodeClosedHeading(doc, n)) return;
    const auto plan = org::ExtractNodePlanning(doc, n);
    if ((n.kind == org::NodeKind::User || n.kind == org::NodeKind::Merge) &&
        plan.scheduled && plan.scheduled->active) {
      if (!earliest || plan.scheduled->time_point < earliest->time_point) {
        earliest = *plan.scheduled;
      }
    }
    if (plan.deadline && plan.deadline->active &&
        plan.deadline->time_point <= soon) {
      ++urgent_deadlines;
    }
  });

  std::string out;
  if (earliest) {
    const auto delta = std::chrono::duration_cast<std::chrono::seconds>(
        earliest->time_point - now);
    out = TrKey(TextKey::FooterSchedPrefix) +
          FormatShortScheduleClock(*earliest, now);
    if (delta.count() > 0 && delta < std::chrono::hours(24)) {
      out += " (" + FormatRelativeDurationLocalized(lang, delta) + ")";
    } else if (delta.count() <= 0) {
      out += " (" + TrKey(TextKey::FooterSchedDue) + ")";
    }
  }
  if (urgent_deadlines > 0) {
    if (!out.empty()) out += "  ";
    out += TrKey(TextKey::FooterDeadlineUrgent) + " (" +
           std::to_string(urgent_deadlines) + ")";
  }
  cached_sched_badge = std::move(out);
}

void LlmBridge::Impl::RefreshFooterBadges() {
  SyncCachedTurnMode();
  RefreshContextFooterBadge();
  RefreshScheduleFooterBadge();
}

}  // namespace orgness::ui
