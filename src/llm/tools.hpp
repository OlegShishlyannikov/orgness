#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "llm/types.hpp"
#include "org/document.hpp"

namespace orgness::llm {

class BgProcessManager;
struct ToolOutput;

struct QuestionRequest {
  uint64_t id = 0;
  std::string assistant_node_id;
  std::string question;
  std::vector<std::string> options;
  bool multi_select = false;
};

struct QuestionAnswer {
  bool cancelled = false;
  std::vector<std::string> selected_options;
  std::string custom_text;
};

enum class OrgMutationKind {
  Schedule,
  AddTodo,
  SetStatus,
};

struct OrgMutationRequest {
  uint64_t id = 0;
  std::string assistant_node_id;
  OrgMutationKind kind = OrgMutationKind::Schedule;
  std::string node_id;
  std::string parent_id;
  std::string title;
  std::string body;
  std::string scheduled;
  std::string deadline;
  std::string keyword;
};

struct SubagentRequest {
  uint64_t id = 0;
  std::string parent_assistant_id;
  std::string role;
  std::string prompt;
  std::string profile;
  bool readonly = true;
  std::string context_mode = "isolated";  // "isolated" | "branch"
  int depth = 1;
};

struct ToolContext {
  std::shared_ptr<const org::OrgDocument> doc;
  std::string current_node_id;
  std::filesystem::path session_path;
  std::filesystem::path workspace_dir;
  std::function<bool()> is_cancelled;
  std::string sandbox_mode = "none";
  std::function<void(std::string_view)> on_progress = {};
  BgProcessManager* bg_processes = nullptr;
  std::function<QuestionAnswer(const QuestionRequest&)> ask_question = {};
  std::function<ToolOutput(const OrgMutationRequest&)> apply_org_mutation = {};
  std::function<ToolOutput(const SubagentRequest&)> invoke_subagent = {};
  std::function<void(std::string_view)> register_secret = {};
  int subagent_depth = 0;

  ToolContext() = default;
  ToolContext(std::shared_ptr<const org::OrgDocument> d,
              std::string cur_id,
              std::filesystem::path session = {},
              std::filesystem::path workspace = {},
              std::function<bool()> cancel_fn = {},
              std::string sandbox = "none")
      : doc(std::move(d)),
        current_node_id(std::move(cur_id)),
        session_path(std::move(session)),
        workspace_dir(std::move(workspace)),
        is_cancelled(std::move(cancel_fn)),
        sandbox_mode(std::move(sandbox)) {}
};

struct ToolOutput {
  std::string content;
  bool is_error = false;
  std::string summary;
  std::string result_lang;
  bool persist_node = false;
  std::string checkpoint_id;
  // When set, persisted .org TOOL nodes store this redacted text instead of
  // `content` and artifact offloading is suppressed, while `content` is still
  // returned in-memory to the active LLM turn.
  std::optional<std::string> log_output_override;

  ToolOutput() = default;
  ToolOutput(std::string c,
             bool err = false,
             std::string sum = {},
             std::string lang = {},
             bool persist = false,
             std::string cp_id = {},
             std::optional<std::string> log_override = std::nullopt)
      : content(std::move(c)),
        is_error(err),
        summary(std::move(sum)),
        result_lang(std::move(lang)),
        persist_node(persist),
        checkpoint_id(std::move(cp_id)),
        log_output_override(std::move(log_override)) {}
};

class ToolRegistry {
 public:
  using Handler = std::function<ToolOutput(const nlohmann::json& args,
                                           const ToolContext& ctx)>;

  void Register(ToolSpec spec, Handler handler) {
    const std::lock_guard<std::mutex> lock(mu_);
    const std::string name = spec.name;
    auto it = index_.find(name);
    if (it != index_.end()) {
      entries_[it->second] = {std::move(spec), std::move(handler)};
      return;
    }
    index_.emplace(name, entries_.size());
    entries_.push_back({std::move(spec), std::move(handler)});
  }

  void RemoveIf(const std::function<bool(std::string_view)>& pred) {
    if (!pred) {
      return;
    }
    const std::lock_guard<std::mutex> lock(mu_);
    std::vector<Entry> kept;
    kept.reserve(entries_.size());
    index_.clear();
    for (auto& e : entries_) {
      if (pred(e.spec.name)) {
        continue;
      }
      index_.emplace(e.spec.name, kept.size());
      kept.push_back(std::move(e));
    }
    entries_ = std::move(kept);
  }

  std::vector<ToolSpec> Specs() const {
    const std::lock_guard<std::mutex> lock(mu_);
    std::vector<ToolSpec> out;
    out.reserve(entries_.size());
    for (const auto& e : entries_) {
      out.push_back(e.spec);
    }
    return out;
  }

  bool RequiresApproval(std::string_view name) const {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = index_.find(std::string(name));
    return it != index_.end() && entries_[it->second].spec.requires_approval;
  }

  bool IsMutating(std::string_view name) const {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = index_.find(std::string(name));
    if (it == index_.end()) {
      return false;
    }
    const auto& spec = entries_[it->second].spec;
    return spec.is_mutating.value_or(spec.requires_approval);
  }

  ToolOutput Execute(std::string_view name,
                     std::string_view arguments_json,
                     const ToolContext& ctx) const {
    Handler handler;
    {
      const std::lock_guard<std::mutex> lock(mu_);
      const auto it = index_.find(std::string(name));
      if (it == index_.end()) {
        return {"unknown tool: " + std::string(name), true, ""};
      }
      handler = entries_[it->second].handler;
    }
    nlohmann::json args = nlohmann::json::object();
    if (!arguments_json.empty()) {
      args = nlohmann::json::parse(arguments_json, nullptr, false);
      if (args.is_discarded() || !args.is_object()) {
        return {"invalid JSON arguments object for tool " + std::string(name),
                true, ""};
      }
    }
    try {
      return handler(args, ctx);
    } catch (const std::exception& ex) {
      return {std::string("tool error: ") + ex.what(), true, ""};
    }
  }

 private:
  struct Entry {
    ToolSpec spec;
    Handler handler;
  };
  mutable std::mutex mu_;
  std::vector<Entry> entries_;
  std::unordered_map<std::string, size_t> index_;
};

void RegisterReadOnlyOrgTools(ToolRegistry& registry);
void RegisterInteractiveAndOrgMutationTools(ToolRegistry& registry);
ToolOutput ApplyOrgMutation(org::OrgDocument& doc,
                            const OrgMutationRequest& req);
void RegisterFileTools(ToolRegistry& registry);

}  // namespace orgness::llm
