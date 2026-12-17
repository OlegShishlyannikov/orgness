#include "llm/subagents.hpp"

#include "org/escape.hpp"

#include <utility>
#include <vector>

namespace orgness::llm {

namespace {

ToolOutput HandleInvokeSubagent(const nlohmann::json& args,
                                const ToolContext& ctx) {
  if (ctx.subagent_depth >= kMaxSubagentDepth) {
    return {"maximum subagent nesting depth (" +
                std::to_string(kMaxSubagentDepth) + ") reached",
            true, "invoke_subagent", "", true};
  }
  if (!args.contains("role") || !args["role"].is_string() ||
      args["role"].get_ref<const std::string&>().empty()) {
    return {"missing required non-empty parameter: role", true,
            "invoke_subagent", "", true};
  }
  if (!args.contains("prompt") || !args["prompt"].is_string() ||
      args["prompt"].get_ref<const std::string&>().empty()) {
    return {"missing required non-empty parameter: prompt", true,
            "invoke_subagent", "", true};
  }
  if (!ctx.invoke_subagent) {
    return {"subagent orchestration is unavailable in this environment", true,
            "invoke_subagent", "", true};
  }

  SubagentRequest req;
  req.role = args["role"].get<std::string>();
  req.prompt = args["prompt"].get<std::string>();
  req.profile = args.value("profile", std::string{});
  req.readonly = args.value("readonly", true);
  req.context_mode = args.value("context_mode", std::string("isolated"));
  if (req.context_mode != "isolated" && req.context_mode != "branch") {
    req.context_mode = "isolated";
  }
  req.depth = ctx.subagent_depth + 1;
  return ctx.invoke_subagent(req);
}

}  // namespace

void RegisterSubagentTools(ToolRegistry& registry) {
  registry.Register(
      ToolSpec{
          .name = "invoke_subagent",
          .description =
              "Delegate a focused subtask to a nested Org-native subagent "
              "branch inside the current session (starts a collapsed child "
              "thread and returns the subagent's final reply; max nesting "
              "depth 2).",
          .input_schema =
              {
                  {"type", "object"},
                  {"required", nlohmann::json::array({"role", "prompt"})},
                  {"properties",
                   {
                       {"role",
                        {{"type", "string"},
                         {"description",
                          "Short role title (e.g. 'Code Researcher', 'Test Reviewer')."}}},
                       {"prompt",
                        {{"type", "string"},
                         {"description",
                          "Self-contained task instructions and expected output."}}},
                       {"profile",
                        {{"type", "string"},
                         {"description",
                          "Optional profile name from * Profiles in config.org."}}},
                       {"readonly",
                        {{"type", "boolean"},
                         {"description",
                          "Run subagent in read-only Plan Mode (default true)."}}},
                       {"context_mode",
                        {{"type", "string"},
                         {"enum", nlohmann::json::array({"isolated", "branch"})},
                         {"description",
                          "'isolated' starts a fresh :THREAD: new branch (default); "
                          "'branch' inherits parent conversation context."}}},
                   }},
              },
          .requires_approval = false,
      },
      HandleInvokeSubagent);
}

bool SpawnSubagentBranch(org::OrgDocument& doc,
                         const SubagentRequest& req,
                         std::string& out_user_id,
                         std::string& out_assistant_id,
                         std::string* error_out) {
  out_user_id.clear();
  out_assistant_id.clear();
  if (req.parent_assistant_id.empty() || !doc.Find(req.parent_assistant_id)) {
    if (error_out) {
      *error_out = "parent assistant node not found: " + req.parent_assistant_id;
    }
    return false;
  }

  auto sanitize_single_line = [](std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
      out.push_back((c == '\r' || c == '\n') ? ' ' : c);
    }
    return out;
  };
  const std::string safe_role = sanitize_single_line(req.role);
  const std::string safe_profile = sanitize_single_line(req.profile);
  const std::string safe_prompt = org::EscapeOrgBodyHeadings(req.prompt);

  std::vector<std::pair<std::string, std::string>> user_props;
  user_props.emplace_back("SUBAGENT", "t");
  user_props.emplace_back("SUBAGENT_ROLE", safe_role);
  user_props.emplace_back("COLLAPSED", "t");
  if (req.context_mode == "isolated") {
    user_props.emplace_back("THREAD", "new");
  }
  if (!safe_profile.empty()) {
    user_props.emplace_back("PROFILE", safe_profile);
  }
  if (req.readonly) {
    user_props.emplace_back("MODE", "plan");
  }

  const std::string user_title = "Subagent: " + safe_role;
  const std::string uid = org::AddChildNode(
      doc, req.parent_assistant_id, org::NodeKind::User, user_title,
      safe_prompt, user_props);
  if (uid.empty()) {
    if (error_out) *error_out = "failed to create subagent USER node";
    return false;
  }

  std::vector<std::pair<std::string, std::string>> asst_props = {
      {"STATUS", "running"},
      {"SUBAGENT", "t"},
  };
  const std::string aid = org::AddChildNode(
      doc, uid, org::NodeKind::Assistant, "THINKING", "", asst_props);
  if (aid.empty()) {
    if (error_out) *error_out = "failed to create subagent ASSISTANT node";
    return false;
  }
  if (org::OrgNode* unode = doc.Find(uid)) {
    unode->collapsed = true;
  }
  out_user_id = uid;
  out_assistant_id = aid;
  return true;
}

}  // namespace orgness::llm
