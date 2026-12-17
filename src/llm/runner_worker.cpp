#include "llm/runner.hpp"
#include "llm/runner_internal.hpp"
#include "util/log.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <future>
#include <ranges>
#include <utility>

namespace orgness::llm {

namespace {

constexpr size_t kToolPreviewMaxBytes = 4096;
constexpr size_t kToolModelMaxBytes = 16 * 1024;
constexpr size_t kToolModelHeadBytes = 10 * 1024;
constexpr size_t kToolModelTailBytes = 5 * 1024;
constexpr size_t kTitlePromptUserMaxBytes = 600;
constexpr size_t kTitlePromptReplyMaxBytes = 1200;
constexpr size_t kLiveToolTailMaxBytes = 4096;
constexpr size_t kLiveToolTailMaxLines = 20;
constexpr size_t kMaxParallelReadTools = 4;

bool IsParallelSafeTool(std::string_view name) {
  return name == "read_file" || name == "list_dir" || name == "grep" ||
         name == "org_outline" || name == "org_read_node" ||
         name == "org_get_branch" || name == "memory_read" ||
         name == "web_fetch" || name == "web_search" || name == "bg_output";
}

void AppendLiveTail(std::string& dst, std::string_view chunk) {
  if (chunk.empty()) {
    return;
  }
  dst.append(chunk);
  if (dst.size() > kLiveToolTailMaxBytes * 2) {
    dst.erase(0, dst.size() - kLiveToolTailMaxBytes);
  }
  // Keep at most kLiveToolTailMaxLines trailing lines.
  size_t nl_count = 0;
  size_t cut = 0;
  for (size_t i = dst.size(); i > 0; --i) {
    if (dst[i - 1] == '\n') {
      ++nl_count;
      if (nl_count > kLiveToolTailMaxLines) {
        cut = i;
        break;
      }
    }
  }
  if (cut > 0) {
    dst.erase(0, cut);
  }
  if (dst.size() > kLiveToolTailMaxBytes) {
    size_t start = dst.size() - kLiveToolTailMaxBytes;
    while (start < dst.size() &&
           (static_cast<unsigned char>(dst[start]) & 0xC0) == 0x80) {
      ++start;
    }
    dst.erase(0, start);
  }
}

std::string SanitizeGeneratedTitle(std::string_view raw) {
  size_t pos = 0;
  std::string_view chosen;
  while (pos < raw.size()) {
    const size_t nl = raw.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? raw.size() : nl;
    std::string_view line = raw.substr(pos, end - pos);
    auto is_trim_front = [](char c) {
      return c == ' ' || c == '\t' || c == '\r' || c == '#' || c == '*' ||
             c == '-' || c == '"' || c == '\'' || c == '`';
    };
    auto is_trim_back = [](char c) {
      return c == ' ' || c == '\t' || c == '\r' || c == '"' || c == '\'' ||
             c == '`' || c == '.' || c == ':';
    };
    while (!line.empty()) {
      if (is_trim_front(line.front())) {
        line.remove_prefix(1);
      } else if (line.starts_with("«")) {
        line.remove_prefix(2);
      } else {
        break;
      }
    }
    while (!line.empty()) {
      if (is_trim_back(line.back())) {
        line.remove_suffix(1);
      } else if (line.ends_with("»")) {
        line.remove_suffix(2);
      } else {
        break;
      }
    }
    if (!line.empty()) {
      chosen = line;
      break;
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return std::string(chosen);
}

std::string GenerateTitleWithLlm(LlmProvider& provider,
                                 const ResolvedConfig& base_config,
                                 std::string_view api_key,
                                 std::string_view user_text,
                                 std::string_view reply_text,
                                 const std::function<bool()>& is_cancelled,
                                 Usage& total_usage,
                                 std::string_view run_id,
                                 const detail::RunSecretScrubber* scrubber) {
  ResolvedConfig cfg = base_config;
  cfg.thinking_budget.reset();
  if (cfg.reasoning_effort.has_value()) {
    cfg.reasoning_effort = "none";
  }
  cfg.temperature = 0.2;
  cfg.max_tokens = 256;

  static constexpr std::string_view kSys =
      "Generate a concise, informative heading title (3 to 7 words) summarizing "
      "the assistant reply in the same language as the conversation. Output "
      "ONLY the plain title text: no quotes, no markdown formatting, no "
      "leading symbols, and no trailing period.";
  Message prompt;
  prompt.role = Role::User;
  if (!user_text.empty()) {
    prompt.text =
        "Prompt:\n" +
        util::TruncateUtf8Prefix(user_text, kTitlePromptUserMaxBytes) + "\n\n";
  }
  prompt.text +=
      "Reply:\n" +
      util::TruncateUtf8Prefix(reply_text, kTitlePromptReplyMaxBytes);

  const TurnResult res = provider.StreamTurn(cfg, api_key, kSys, {prompt}, {},
                                             is_cancelled, nullptr);
  total_usage.Add(res.usage);
  if (res.stop_reason == StopReason::Error ||
      res.stop_reason == StopReason::Cancelled) {
    const std::string safe_err =
        scrubber ? scrubber->Scrub(res.error) : res.error;
    util::Log().debug("llm run={} title generation skipped status={} err='{}'",
                      run_id, static_cast<int>(res.stop_reason), safe_err);
    return {};
  }
  std::string title = SanitizeGeneratedTitle(res.text);
  if (scrubber) {
    title = scrubber->Scrub(std::move(title));
  }
  util::Log().debug("llm run={} generated title='{}'", run_id, title);
  return title;
}

std::string StripFilePrefix(std::string_view link) {
  if (link.starts_with("file:")) {
    link.remove_prefix(5);
  }
  return std::string(link);
}

nlohmann::json ParseToolArgs(const ToolCall& tc) {
  if (tc.arguments_json.empty()) {
    return nlohmann::json::object();
  }
  auto j = nlohmann::json::parse(tc.arguments_json, nullptr, false);
  return j.is_discarded() ? nlohmann::json::object() : std::move(j);
}

}  // namespace

class RunWorker {
 public:
  RunWorker(RunManager& mgr, RunManager::ActiveRun* run, RunRequest req)
      : mgr_(mgr),
        run_(run),
        req_(std::move(req)),
        scrubber_(run && run->scrubber
                      ? run->scrubber
                      : std::make_shared<detail::RunSecretScrubber>()) {
    is_cancelled_ = [r = run_]() {
      return r->cancelled.load(std::memory_order_acquire);
    };
  }

  void Execute() {
    util::Log().info(
        "llm run={} start target={} provider='{}' model='{}' url='{}' msgs={}",
        run_->assistant_node_id, req_.target_node_id, req_.config.provider_name,
        req_.config.model, req_.config.base_url, req_.context.messages.size());

    std::string key_err;
    if (!mgr_.secret_cache_.Resolve(req_.config.read_api_key_command,
                                    is_cancelled_, api_key_, key_err)) {
      Finish(is_cancelled_() ? org::NodeStatus::Cancelled
                             : org::NodeStatus::Error,
             {}, {}, {}, {}, std::move(key_err));
      return;
    }
    if (!api_key_.empty()) {
      scrubber_->Register(api_key_);
    }

    provider_ = mgr_.provider_factory_(req_.config.protocol);
    if (!provider_) {
      Finish(org::NodeStatus::Error, {}, {}, {}, {},
             "provider factory returned null");
      return;
    }

    for (auto it = req_.context.messages.rbegin();
         it != req_.context.messages.rend(); ++it) {
      if (it->role == Role::User && !it->text.empty()) {
        last_user_text_ = it->text;
        break;
      }
    }

    messages_ = std::move(req_.context.messages);
    if (!req_.disable_tools) {
      // Sync MCP servers on the worker thread so launching a run never stalls
      // the UI event loop on stdio spawns or HTTP tools/list discovery.
      mgr_.SyncMcpTools(mgr_.GetGlobalConfig());
      for (auto& sp : mgr_.tools_.Specs()) {
        if (req_.plan_mode && sp.is_mutating.value_or(sp.requires_approval)) {
          continue;
        }
        specs_.push_back(std::move(sp));
      }
    }
    if (req_.plan_mode) {
      if (!req_.context.system_prompt.empty()) {
        req_.context.system_prompt += "\n\n";
      }
      req_.context.system_prompt +=
          "[PLAN MODE ACTIVE: Read-only analysis. File-mutating and shell tools "
          "are disabled until the user exits Plan Mode. Present a clear, "
          "structured plan and ask for approval.]";
    }

    tool_ctx_ = BuildToolContext();

    const int max_steps = req_.config.max_tool_steps;
    for (int step = 1; max_steps <= 0 || step <= max_steps; ++step) {
      if (is_cancelled_()) {
        Finish(org::NodeStatus::Cancelled, {}, {}, {}, total_usage_, {});
        return;
      }
      if (!RunStep(step)) {
        return;
      }
    }

    Finish(org::NodeStatus::Error, {}, {}, {}, total_usage_,
           "max tool steps exceeded");
  }

 private:
  void Finish(org::NodeStatus status,
              std::string title,
              std::string thinking,
              std::string text,
              Usage usage,
              std::string error) {
    title = scrubber_->Scrub(std::move(title));
    thinking = scrubber_->Scrub(std::move(thinking));
    text = scrubber_->Scrub(std::move(text));
    error = scrubber_->Scrub(std::move(error));
    util::Log().info(
        "llm run={} finished status='{}' text_bytes={} thinking_bytes={} "
        "in_tok={} out_tok={} cache_tok={} err='{}'",
        run_->assistant_node_id, org::NodeStatusLabel(status), text.size(),
        thinking.size(), usage.input_tokens, usage.output_tokens,
        usage.cache_read_tokens, error);
    if (!req_.hooks.empty()) {
      const nlohmann::json payload = {
          {"event", "on_finish"},
          {"assistant_node_id", run_->assistant_node_id},
          {"status", std::string(org::NodeStatusLabel(status))},
          {"title", title},
          {"error", error},
          {"workspace", req_.workspace_dir.string()},
          {"session", req_.session_path.string()},
          {"input_tokens", usage.input_tokens},
          {"output_tokens", usage.output_tokens},
      };
      (void)util::RunHooks(
          req_.hooks, "on_finish", payload,
          {{"ORGNESS_NODE_ID", run_->assistant_node_id},
           {"ORGNESS_STATUS", std::string(org::NodeStatusLabel(status))},
           {"ORGNESS_WORKSPACE", req_.workspace_dir.string()},
           {"ORGNESS_SESSION", req_.session_path.string()}});
    }
    {
      const std::lock_guard<std::mutex> lock(run_->mu);
      run_->live_dirty = false;
      run_->live_tool_output.clear();
      run_->final_state =
          RunFinal{status, std::move(title), std::move(thinking),
                   std::move(text), usage, std::move(error)};
      run_->finished = true;
    }
    mgr_.Notify(run_, /*immediate=*/true);
  }

  ToolContext BuildToolContext() {
    ToolContext ctx{req_.doc_snapshot, req_.target_node_id, req_.session_path,
                    req_.workspace_dir, is_cancelled_,
                    req_.config.sandbox_mode};
    ctx.bg_processes = &mgr_.bg_processes_;
    ctx.on_progress = [this](std::string_view chunk) {
      if (chunk.empty()) {
        return;
      }
      const std::string safe_chunk = scrubber_->Scrub(std::string(chunk));
      bool fire = false;
      {
        const std::lock_guard<std::mutex> lock(run_->mu);
        AppendLiveTail(run_->live_tool_output, safe_chunk);
        run_->live_tool_output =
            scrubber_->Scrub(std::move(run_->live_tool_output));
        run_->live_dirty = true;
        const auto now = std::chrono::steady_clock::now();
        if ((now - run_->last_wakeup) >= detail::kStreamThrottle) {
          run_->last_wakeup = now;
          fire = true;
        }
      }
      if (fire && mgr_.on_wakeup_) {
        mgr_.on_wakeup_();
      }
    };
    ctx.register_secret = [this](std::string_view s) {
      if (!s.empty()) {
        scrubber_->Register(s);
      }
    };
    ctx.ask_question = [this](const QuestionRequest& q) {
      return mgr_.RequestQuestion(run_, q, is_cancelled_);
    };
    ctx.apply_org_mutation = [this](const OrgMutationRequest& m) {
      return mgr_.RequestOrgMutation(run_, m, is_cancelled_);
    };
    ctx.subagent_depth = req_.subagent_depth;
    const bool force_readonly =
        req_.plan_mode ||
        req_.tool_approval_mode == ToolApprovalMode::Readonly;
    ctx.invoke_subagent = [this, force_readonly](SubagentRequest s) {
      if (force_readonly) {
        s.readonly = true;
      }
      return mgr_.RequestSubagent(run_, std::move(s), is_cancelled_);
    };
    return ctx;
  }

  PolicyDecision EvaluatePolicy(const ToolCall& tc,
                                const nlohmann::json& args_obj) {
    const ToolApprovalMode effective_mode =
        req_.require_tool_approval ? req_.tool_approval_mode
                                   : ToolApprovalMode::Auto;
    std::vector<PolicyRule> session_rules_snap;
    {
      const std::lock_guard<std::mutex> lock(mgr_.approval_mu_);
      session_rules_snap = mgr_.session_policy_rules_;
    }
    return req_.policy.Evaluate(
        tc.name, args_obj, mgr_.tools_.RequiresApproval(tc.name),
        req_.workspace_dir, req_.plan_mode, effective_mode, session_rules_snap,
        mgr_.tools_.IsMutating(tc.name));
  }

  util::HookOutcome RunPreHook(const ToolCall& tc,
                               const nlohmann::json& args_obj) {
    if (req_.hooks.empty()) {
      return {};
    }
    const nlohmann::json payload = {
        {"event", "pre_tool"},
        {"assistant_node_id", run_->assistant_node_id},
        {"tool", tc.name},
        {"args", scrubber_->ScrubJson(args_obj)},
        {"workspace", req_.workspace_dir.string()},
        {"session", req_.session_path.string()},
    };
    return util::RunHooks(req_.hooks, "pre_tool", payload,
                          {{"ORGNESS_TOOL", tc.name},
                           {"ORGNESS_WORKSPACE", req_.workspace_dir.string()},
                           {"ORGNESS_SESSION", req_.session_path.string()},
                           {"ORGNESS_NODE_ID", run_->assistant_node_id}},
                          is_cancelled_);
  }

  void RunPostHook(const ToolCall& tc,
                   const nlohmann::json& args_obj,
                   const ToolOutput& out) {
    if (req_.hooks.empty() || is_cancelled_()) {
      return;
    }
    const nlohmann::json payload = {
        {"event", "post_tool"},
        {"assistant_node_id", run_->assistant_node_id},
        {"tool", tc.name},
        {"args", scrubber_->ScrubJson(args_obj)},
        {"is_error", out.is_error},
        {"summary", scrubber_->Scrub(out.summary)},
        {"workspace", req_.workspace_dir.string()},
        {"session", req_.session_path.string()},
    };
    (void)util::RunHooks(req_.hooks, "post_tool", payload,
                         {{"ORGNESS_TOOL", tc.name},
                          {"ORGNESS_WORKSPACE", req_.workspace_dir.string()},
                          {"ORGNESS_SESSION", req_.session_path.string()},
                          {"ORGNESS_NODE_ID", run_->assistant_node_id}},
                         is_cancelled_);
  }

  void RecordToolResult(int step,
                        CompletedStep& completed,
                        const ToolCall& tc,
                        ToolOutput out) {
    const bool has_log_override = out.log_output_override.has_value();
    if (tc.name == "read_secret" && !out.is_error && !out.content.empty()) {
      scrubber_->Register(out.content);
    }
    util::Log().debug(
        "llm run={} step={} tool='{}' err={} out_bytes={} redacted={}",
        run_->assistant_node_id, step, tc.name, out.is_error,
        has_log_override ? 0 : out.content.size(), has_log_override);

    org::ToolNodeRecord rec;
    rec.tool_call_id = tc.id;
    rec.tool_name = tc.name;
    rec.summary = scrubber_->Scrub(out.summary);
    rec.args_json = scrubber_->Scrub(
        tc.arguments_json.empty() ? std::string("{}") : tc.arguments_json);
    rec.result_lang = out.result_lang;
    rec.is_error = out.is_error;
    rec.persist_node = out.persist_node;
    rec.checkpoint_id = out.checkpoint_id;

    std::string model_payload = out.content;
    if (has_log_override) {
      // Never persist raw secret output to .org or .artifacts/tool-*.log.
      rec.output = *out.log_output_override;
      rec.truncated = false;
    } else {
      const std::string log_content = scrubber_->Scrub(out.content);
      const bool offload_artifact =
          !req_.session_path.empty() &&
          (log_content.size() > kToolModelMaxBytes ||
           (log_content.size() > kToolPreviewMaxBytes &&
            (req_.record_tool_artifacts || out.persist_node)));
      if (offload_artifact) {
        const auto saved = org::WriteBytesToArtifacts(
            req_.session_path, "tool", "log", log_content);
        if (saved.error.empty() && !saved.relative_link.empty()) {
          rec.artifact_rel_path = StripFilePrefix(saved.relative_link);
        }
      }
      if (log_content.size() > kToolPreviewMaxBytes) {
        rec.truncated = true;
        rec.output = util::TruncateUtf8Prefix(log_content, kToolPreviewMaxBytes);
      } else {
        rec.output = log_content;
      }
    }
    if (out.content.size() > kToolModelMaxBytes) {
      const std::string head =
          util::TruncateUtf8Prefix(out.content, kToolModelHeadBytes);
      const std::string tail =
          util::TruncateUtf8Suffix(out.content, kToolModelTailBytes);
      const size_t omitted =
          out.content.size() > (head.size() + tail.size())
              ? (out.content.size() - head.size() - tail.size())
              : 0;
      model_payload = head + "\n\n[... " + std::to_string(omitted) +
                      " bytes omitted ...]\n\n" + tail;
      if (!rec.artifact_rel_path.empty()) {
        model_payload += "\n[output truncated (" +
                         std::to_string(out.content.size()) +
                         " bytes total); full log saved to " +
                         rec.artifact_rel_path +
                         " — use read_file with offset/limit to inspect]";
      } else {
        model_payload += "\n[output truncated (" +
                         std::to_string(out.content.size()) +
                         " bytes total)]";
      }
    }
    completed.tools.push_back(std::move(rec));

    Message tool_msg;
    tool_msg.role = Role::Tool;
    tool_msg.tool_call_id = tc.id;
    tool_msg.tool_name = tc.name;
    tool_msg.is_tool_error = out.is_error;
    tool_msg.text = std::move(model_payload);
    messages_.push_back(std::move(tool_msg));
  }

  void ExecuteParallelBatch(int step,
                            CompletedStep& completed,
                            const std::vector<ToolCall>& calls,
                            size_t batch_start,
                            const std::vector<nlohmann::json>& batch_args) {
    const size_t n = batch_args.size();
    std::vector<std::optional<ToolOutput>> immediate(n);
    std::vector<std::future<ToolOutput>> futures(n);
    for (size_t k = 0; k < n; ++k) {
      const ToolCall& tc = calls[batch_start + k];
      const auto pre = RunPreHook(tc, batch_args[k]);
      if (pre.blocked) {
        const auto info = detail::BuildApprovalRequest(
            0, run_->assistant_node_id, tc, req_.workspace_dir);
        immediate[k] = ToolOutput{pre.message, true, info.summary, "",
                                  /*persist_node=*/true};
      } else {
        futures[k] = std::async(
            std::launch::async, [this, &tc]() {
              return mgr_.tools_.Execute(tc.name, tc.arguments_json, tool_ctx_);
            });
      }
    }
    for (size_t k = 0; k < n; ++k) {
      const ToolCall& tc = calls[batch_start + k];
      ToolOutput out =
          immediate[k].has_value() ? std::move(*immediate[k]) : futures[k].get();
      if (!immediate[k].has_value()) {
        RunPostHook(tc, batch_args[k], out);
      }
      RecordToolResult(step, completed, tc, std::move(out));
    }
  }

  void FlushCancelledStep(CompletedStep& completed) {
    if (!completed.tools.empty()) {
      completed.thinking = scrubber_->Scrub(std::move(completed.thinking));
      completed.text = scrubber_->Scrub(std::move(completed.text));
      {
        const std::lock_guard<std::mutex> lock(run_->mu);
        run_->pending_steps.push_back(std::move(completed));
      }
      Finish(org::NodeStatus::Cancelled, {}, {}, {}, total_usage_, {});
    } else {
      Finish(org::NodeStatus::Cancelled, {}, std::move(completed.thinking),
             std::move(completed.text), total_usage_, {});
    }
  }

  // Returns false if the run was cancelled mid-approval and Finish() was called.
  bool ExecuteSingleTool(int step,
                         CompletedStep& completed,
                         const ToolCall& tc) {
    const nlohmann::json parsed_args = ParseToolArgs(tc);
    const PolicyDecision pdec = EvaluatePolicy(tc, parsed_args);
    ToolOutput out;
    bool executed = false;

    if (pdec.effect == PolicyEffect::Deny) {
      const auto info = detail::BuildApprovalRequest(
          0, run_->assistant_node_id, tc, req_.workspace_dir);
      util::Log().info("llm run={} step={} tool='{}' denied by policy: {}",
                       run_->assistant_node_id, step, tc.name,
                       scrubber_->Scrub(pdec.reason));
      out = ToolOutput{pdec.reason.empty()
                           ? ("tool denied by policy: " + tc.name)
                           : pdec.reason,
                       true, info.summary, "", /*persist_node=*/true};
    } else {
      bool allowed = true;
      if (pdec.effect == PolicyEffect::Ask) {
        const bool ok = mgr_.RequestApproval(
            run_, tc, pdec.suggested_pattern, req_.workspace_dir, req_.hooks,
            is_cancelled_);
        if (is_cancelled_()) {
          FlushCancelledStep(completed);
          return false;
        }
        if (!ok) {
          allowed = false;
          const auto info = detail::BuildApprovalRequest(
              0, run_->assistant_node_id, tc, req_.workspace_dir);
          util::Log().info("llm run={} step={} tool='{}' denied by user",
                           run_->assistant_node_id, step, tc.name);
          out = ToolOutput{"user denied tool execution: " + tc.name, true,
                           info.summary, "", /*persist_node=*/true};
        }
      }
      if (allowed) {
        const auto pre = RunPreHook(tc, parsed_args);
        if (pre.blocked) {
          const auto info = detail::BuildApprovalRequest(
              0, run_->assistant_node_id, tc, req_.workspace_dir);
          util::Log().info("llm run={} step={} tool='{}' blocked by hook: {}",
                           run_->assistant_node_id, step, tc.name,
                           scrubber_->Scrub(pre.message));
          out = ToolOutput{pre.message, true, info.summary, "",
                           /*persist_node=*/true};
        } else {
          {
            const std::lock_guard<std::mutex> lock(run_->mu);
            run_->live_tool_output.clear();
          }
          out = mgr_.tools_.Execute(tc.name, tc.arguments_json, tool_ctx_);
          executed = true;
          {
            const std::lock_guard<std::mutex> lock(run_->mu);
            if (!run_->live_tool_output.empty()) {
              run_->live_tool_output.clear();
              run_->live_dirty = true;
            }
          }
        }
      }
    }
    if (executed) {
      if (tc.name == "read_secret" && !out.content.empty()) {
        scrubber_->Register(out.content);
      }
      RunPostHook(tc, parsed_args, out);
    }
    RecordToolResult(step, completed, tc, std::move(out));
    return true;
  }

  // Executes one provider turn and its tool calls. Returns true to continue to
  // the next step, false once the run has terminated via Finish().
  bool RunStep(int step) {
    bool step_saw_thinking = false;
    detail::RunSecretScrubber::StreamBuffer thinking_stream_buf;
    detail::RunSecretScrubber::StreamBuffer text_stream_buf;
    auto on_event = [&](const StreamEvent& ev) {
      if (ev.kind != StreamEvent::Kind::TextDelta &&
          ev.kind != StreamEvent::Kind::ThinkingDelta) {
        return;
      }
      bool fire = false;
      {
        const std::lock_guard<std::mutex> lock(run_->mu);
        if (ev.kind == StreamEvent::Kind::ThinkingDelta) {
          if (!step_saw_thinking) {
            run_->live_thinking.clear();
            thinking_stream_buf.Clear();
            step_saw_thinking = true;
          }
          scrubber_->AppendStream(thinking_stream_buf, run_->live_thinking,
                                  ev.text);
        } else {
          scrubber_->AppendStream(text_stream_buf, run_->live_text, ev.text);
        }
        run_->live_dirty = true;
        const auto now = std::chrono::steady_clock::now();
        if ((now - run_->last_wakeup) >= detail::kStreamThrottle) {
          run_->last_wakeup = now;
          fire = true;
        }
      }
      if (fire && mgr_.on_wakeup_) {
        mgr_.on_wakeup_();
      }
    };

    TurnResult turn =
        provider_->StreamTurn(req_.config, api_key_, req_.context.system_prompt,
                              messages_, specs_, is_cancelled_, on_event);
    {
      const std::lock_guard<std::mutex> lock(run_->mu);
      scrubber_->FlushStream(thinking_stream_buf, run_->live_thinking);
      scrubber_->FlushStream(text_stream_buf, run_->live_text);
    }
    total_usage_.Add(turn.usage);

    if (turn.stop_reason == StopReason::Cancelled || is_cancelled_()) {
      Finish(org::NodeStatus::Cancelled, {}, std::move(turn.thinking),
             std::move(turn.text), total_usage_, {});
      return false;
    }
    if (turn.stop_reason == StopReason::Error) {
      if ((turn.http_status == 401 || turn.http_status == 403) &&
          !req_.config.read_api_key_command.empty()) {
        mgr_.secret_cache_.Invalidate(req_.config.read_api_key_command);
      }
      Finish(org::NodeStatus::Error, {}, std::move(turn.thinking),
             std::move(turn.text), total_usage_, std::move(turn.error));
      return false;
    }
    if (turn.stop_reason != StopReason::ToolUse || turn.tool_calls.empty()) {
      std::string title;
      if (req_.generate_title && !turn.text.empty() && !is_cancelled_()) {
        const std::string safe_live_thinking = scrubber_->Scrub(turn.thinking);
        const std::string safe_live_text = scrubber_->Scrub(turn.text);
        {
          const std::lock_guard<std::mutex> lock(run_->mu);
          run_->live_thinking = safe_live_thinking;
          run_->live_text = safe_live_text;
          run_->live_dirty = true;
        }
        mgr_.Notify(run_, /*immediate=*/true);
        title = GenerateTitleWithLlm(*provider_, req_.config, api_key_,
                                     last_user_text_, safe_live_text,
                                     is_cancelled_, total_usage_,
                                     run_->assistant_node_id, scrubber_.get());
      }
      Finish(org::NodeStatus::Done, std::move(title), std::move(turn.thinking),
             std::move(turn.text), total_usage_, {});
      return false;
    }

    CompletedStep completed;
    completed.step_number = step;
    completed.thinking = scrubber_->Scrub(turn.thinking);
    completed.text = scrubber_->Scrub(turn.text);

    Message assistant_msg;
    assistant_msg.role = Role::Assistant;
    assistant_msg.thinking = std::move(turn.thinking);
    assistant_msg.thinking_signature = std::move(turn.thinking_signature);
    assistant_msg.text = std::move(turn.text);
    assistant_msg.tool_calls = turn.tool_calls;
    messages_.push_back(std::move(assistant_msg));

    for (size_t i = 0; i < turn.tool_calls.size();) {
      if (is_cancelled_()) {
        FlushCancelledStep(completed);
        return false;
      }

      // Batch contiguous parallel-safe, policy-Allow read-only tools (up to 4).
      size_t batch_end = i;
      std::vector<nlohmann::json> batch_args;
      while (batch_end < turn.tool_calls.size() &&
             (batch_end - i) < kMaxParallelReadTools &&
             IsParallelSafeTool(turn.tool_calls[batch_end].name)) {
        nlohmann::json parsed = ParseToolArgs(turn.tool_calls[batch_end]);
        const PolicyDecision dec =
            EvaluatePolicy(turn.tool_calls[batch_end], parsed);
        if (dec.effect != PolicyEffect::Allow) {
          break;
        }
        batch_args.push_back(std::move(parsed));
        ++batch_end;
      }

      if (batch_end - i >= 2) {
        ExecuteParallelBatch(step, completed, turn.tool_calls, i, batch_args);
        i = batch_end;
        continue;
      }

      if (!ExecuteSingleTool(step, completed, turn.tool_calls[i])) {
        return false;
      }
      ++i;
    }

    {
      const std::lock_guard<std::mutex> lock(run_->mu);
      run_->pending_steps.push_back(std::move(completed));
      // Retain live_thinking until the next step starts streaming thinking so
      // the :THINKING: drawer does not disappear and reappear between calls.
      run_->live_text.clear();
      run_->live_tool_output.clear();
      run_->live_dirty = true;
    }
    mgr_.Notify(run_, /*immediate=*/true);
    return true;
  }

  RunManager& mgr_;
  RunManager::ActiveRun* run_;
  RunRequest req_;
  std::function<bool()> is_cancelled_;
  std::string api_key_;
  std::unique_ptr<LlmProvider> provider_;
  std::string last_user_text_;
  std::vector<Message> messages_;
  std::vector<ToolSpec> specs_;
  std::shared_ptr<detail::RunSecretScrubber> scrubber_;
  ToolContext tool_ctx_;
  Usage total_usage_;
};

void RunManager::WorkerMain(ActiveRun* run, RunRequest req) {
  try {
    RunWorker worker(*this, run, std::move(req));
    worker.Execute();
  } catch (const std::exception& ex) {
    const std::string err =
        run->scrubber ? run->scrubber->Scrub(std::string("internal error: ") +
                                             ex.what())
                      : (std::string("internal error: ") + ex.what());
    util::Log().error("llm run={} unhandled exception: {}",
                      run->assistant_node_id, err);
    {
      const std::lock_guard<std::mutex> lock(run->mu);
      run->live_dirty = false;
      run->live_tool_output.clear();
      run->final_state =
          RunFinal{org::NodeStatus::Error, {}, {}, {}, {}, err};
      run->finished = true;
    }
    Notify(run, /*immediate=*/true);
  } catch (...) {
    util::Log().error("llm run={} unhandled unknown exception",
                      run->assistant_node_id);
    {
      const std::lock_guard<std::mutex> lock(run->mu);
      run->live_dirty = false;
      run->live_tool_output.clear();
      run->final_state = RunFinal{org::NodeStatus::Error,
                                  {},
                                  {},
                                  {},
                                  {},
                                  "internal error: unknown exception"};
      run->finished = true;
    }
    Notify(run, /*immediate=*/true);
  }
}

}  // namespace orgness::llm
