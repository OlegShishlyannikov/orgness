#include <catch2/catch_test_macros.hpp>

#include "llm/global_config.hpp"
#include "llm/mcp_client.hpp"
#include "llm/policy.hpp"
#include "llm/runner.hpp"
#include "llm/runner_internal.hpp"
#include "llm/subagents.hpp"
#include "org/document.hpp"
#include "org/parser.hpp"
#include "util/hooks.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace fs = std::filesystem;
using namespace orgness;

namespace {

struct TempDirGuard {
  fs::path path;
  explicit TempDirGuard(std::string_view tag) {
    const auto now =
        std::chrono::steady_clock::now().time_since_epoch().count();
    path = fs::temp_directory_path() /
           ("orgness_p6_" + std::string(tag) + "_" + std::to_string(now) +
            "_" + std::to_string(::getpid()));
    fs::create_directories(path);
  }
  ~TempDirGuard() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

struct MockMcpHttpServer {
  int listen_fd = -1;
  uint16_t port = 0;
  std::atomic<bool> stop{false};
  std::atomic<bool> saw_bearer{false};
  std::atomic<bool> saw_session_id{false};
  std::thread th;

  MockMcpHttpServer() {
    listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listen_fd >= 0);
    int opt = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr),
                   sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr),
                          &len) == 0);
    port = ntohs(addr.sin_port);
    REQUIRE(::listen(listen_fd, 8) == 0);

    th = std::thread([this]() {
      while (!stop.load(std::memory_order_acquire)) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        timeval tv{0, 40000};
        if (::select(listen_fd + 1, &rfds, nullptr, nullptr, &tv) <= 0) {
          continue;
        }
        const int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) continue;
        timeval rtv{2, 0};
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
        std::string raw;
        char buf[4096];
        size_t header_end = std::string::npos;
        size_t content_len = 0;
        while (true) {
          const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
          if (n <= 0) break;
          raw.append(buf, static_cast<size_t>(n));
          if (header_end == std::string::npos) {
            header_end = raw.find("\r\n\r\n");
            if (header_end != std::string::npos) {
              const std::string hdrs = raw.substr(0, header_end);
              if (hdrs.find("Authorization: Bearer secret-mcp-tok") !=
                  std::string::npos) {
                saw_bearer.store(true, std::memory_order_release);
              }
              if (hdrs.find("Mcp-Session-Id: sess-42") != std::string::npos) {
                saw_session_id.store(true, std::memory_order_release);
              }
              const auto cl = hdrs.find("Content-Length:");
              if (cl != std::string::npos) {
                content_len = static_cast<size_t>(
                    std::strtoul(hdrs.c_str() + cl + 15, nullptr, 10));
              }
            }
          }
          if (header_end != std::string::npos &&
              raw.size() >= header_end + 4 + content_len) {
            break;
          }
        }
        std::string body_str =
            (header_end != std::string::npos) ? raw.substr(header_end + 4) : "";
        auto req = nlohmann::json::parse(body_str, nullptr, false);
        std::string resp;
        if (req.is_object()) {
          const std::string method = req.value("method", std::string{});
          if (method == "notifications/initialized") {
            resp =
                "HTTP/1.1 202 Accepted\r\nMcp-Session-Id: sess-42\r\n"
                "Content-Length: 0\r\nConnection: close\r\n\r\n";
          } else if (method == "initialize") {
            nlohmann::json j = {
                {"jsonrpc", "2.0"},
                {"id", req["id"]},
                {"result",
                 {{"protocolVersion", "2024-11-05"},
                  {"capabilities", nlohmann::json::object()},
                  {"serverInfo", {{"name", "mock-http"}, {"version", "1.0"}}}}},
            };
            const std::string jb = j.dump();
            resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                   "Mcp-Session-Id: sess-42\r\nContent-Length: " +
                   std::to_string(jb.size()) + "\r\nConnection: close\r\n\r\n" +
                   jb;
          } else if (method == "tools/list") {
            nlohmann::json j = {
                {"jsonrpc", "2.0"},
                {"id", req["id"]},
                {"result",
                 {{"tools",
                   nlohmann::json::array({{
                       {"name", "ping"},
                       {"description", "Ping over SSE"},
                       {"inputSchema",
                        {{"type", "object"},
                         {"properties", {{"msg", {{"type", "string"}}}}}}},
                   }})}}},
            };
            // Return Streamable HTTP SSE response!
            const std::string sse = "event: message\ndata: " + j.dump() + "\n\n";
            resp = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                   "Mcp-Session-Id: sess-42\r\nContent-Length: " +
                   std::to_string(sse.size()) + "\r\nConnection: close\r\n\r\n" +
                   sse;
          } else if (method == "tools/call") {
            const std::string msg =
                req["params"]["arguments"].value("msg", std::string("?"));
            nlohmann::json j = {
                {"jsonrpc", "2.0"},
                {"id", req["id"]},
                {"result",
                 {{"content",
                   nlohmann::json::array(
                       {{{"type", "text"}, {"text", "http-pong:" + msg}}})}}},
            };
            const std::string sse = "data: " + j.dump() + "\n\n";
            resp = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                   "Content-Length: " +
                   std::to_string(sse.size()) + "\r\nConnection: close\r\n\r\n" +
                   sse;
          }
        }
        size_t sent = 0;
        while (sent < resp.size()) {
          const ssize_t w =
              ::send(cfd, resp.data() + sent, resp.size() - sent, 0);
          if (w <= 0) break;
          sent += static_cast<size_t>(w);
        }
        ::close(cfd);
      }
    });
  }

  ~MockMcpHttpServer() {
    stop.store(true, std::memory_order_release);
    if (th.joinable()) th.join();
    if (listen_fd >= 0) ::close(listen_fd);
  }
};

class ScriptedProvider : public llm::LlmProvider {
 public:
  using StepFn = std::function<llm::TurnResult(
      const llm::ResolvedConfig& cfg,
      const std::vector<llm::Message>& messages,
      const std::function<bool()>& is_cancelled)>;

  explicit ScriptedProvider(StepFn fn) : fn_(std::move(fn)) {}

  llm::TurnResult StreamTurn(
      const llm::ResolvedConfig& cfg,
      std::string_view,
      std::string_view,
      const std::vector<llm::Message>& messages,
      const std::vector<llm::ToolSpec>&,
      const std::function<bool()>& is_cancelled,
      const std::function<void(const llm::StreamEvent&)>&) override {
    return fn_(cfg, messages, is_cancelled);
  }

 private:
  StepFn fn_;
};

}  // namespace

TEST_CASE("MCP client works over stdio and Streamable HTTP (SSE) with PolicyEngine",
          "[phase6][mcp]") {
  TempDirGuard tmp("mcp");
  const fs::path py_srv = tmp.path / "mock_mcp.py";
  {
    std::ofstream out(py_srv);
    out << "import json, sys\n"
        << "for line in sys.stdin:\n"
        << "    line = line.strip()\n"
        << "    if not line: continue\n"
        << "    req = json.loads(line)\n"
        << "    m = req.get('method', '')\n"
        << "    if 'id' not in req: continue\n"
        << "    rid = req['id']\n"
        << "    if m == 'initialize':\n"
        << "        resp = {'jsonrpc':'2.0','id':rid,'result':{'protocolVersion':'2024-11-05','capabilities':{}}}\n"
        << "    elif m == 'tools/list':\n"
        << "        resp = {'jsonrpc':'2.0','id':rid,'result':{'tools':[{'name':'echo','description':'Echo text','inputSchema':{'type':'object','properties':{'text':{'type':'string'}}}}]}}\n"
        << "    elif m == 'tools/call':\n"
        << "        txt = req['params']['arguments'].get('text', '')\n"
        << "        resp = {'jsonrpc':'2.0','id':rid,'result':{'content':[{'type':'text','text':'stdio:' + txt}]}}\n"
        << "    else:\n"
        << "        resp = {'jsonrpc':'2.0','id':rid,'error':{'code':-32601,'message':'unknown'}}\n"
        << "    sys.stdout.write(json.dumps(resp) + '\\n')\n"
        << "    sys.stdout.flush()\n";
  }

  MockMcpHttpServer http_srv;

  const std::string cfg_org =
      "* MCP\n"
      "** local-stdio\n"
      ":PROPERTIES:\n"
      ":TRANSPORT: stdio\n"
      ":COMMAND: python3 \"" +
      py_srv.string() +
      "\"\n"
      ":APPROVAL: readonly\n"
      ":END:\n"
      "** remote-http\n"
      ":PROPERTIES:\n"
      ":TRANSPORT: http\n"
      ":URL: http://127.0.0.1:" +
      std::to_string(http_srv.port) +
      "/mcp\n"
      ":READ_API_KEY_COMMAND: echo secret-mcp-tok\n"
      ":APPROVAL: ask\n"
      ":END:\n"
      "* Permissions\n"
      "- deny: mcp__remote-http__*\n";

  const llm::GlobalConfig gcfg = llm::ParseGlobalConfig(cfg_org);
  llm::McpManager mgr;
  llm::ToolRegistry reg;
  llm::SecretCache sc;
  std::vector<std::string> errs;
  mgr.SyncFromConfig(gcfg, reg, &sc, &errs);
  REQUIRE(errs.empty());

  // Both MCP tools discovered with proper approval flags.
  REQUIRE_FALSE(reg.RequiresApproval("mcp__local-stdio__echo"));
  REQUIRE(reg.RequiresApproval("mcp__remote-http__ping"));

  llm::ToolContext ctx;
  const auto r1 =
      reg.Execute("mcp__local-stdio__echo", R"({"text":"hi-mcp"})", ctx);
  REQUIRE_FALSE(r1.is_error);
  REQUIRE(r1.content == "stdio:hi-mcp");

  const auto r2 =
      reg.Execute("mcp__remote-http__ping", R"({"msg":"sse42"})", ctx);
  REQUIRE_FALSE(r2.is_error);
  REQUIRE(r2.content == "http-pong:sse42");
  REQUIRE(http_srv.saw_bearer.load());
  REQUIRE(http_srv.saw_session_id.load());

  // PolicyEngine denies mcp__remote-http__* while allowing readonly local-stdio.
  const auto policy = llm::PolicyEngine::FromGlobalConfig(gcfg);
  const auto d_allow = policy.Evaluate(
      "mcp__local-stdio__echo", nlohmann::json::object(), false, tmp.path,
      false, llm::ToolApprovalMode::Ask, {});
  REQUIRE(d_allow.effect == llm::PolicyEffect::Allow);
  const auto d_deny = policy.Evaluate(
      "mcp__remote-http__ping", nlohmann::json::object(), true, tmp.path, false,
      llm::ToolApprovalMode::Auto, {});
  REQUIRE(d_deny.effect == llm::PolicyEffect::Deny);

  mgr.ShutdownAll();
}

TEST_CASE("Org-native invoke_subagent creates collapsed branch, caps depth, and cascades cancel",
          "[phase6][subagent]") {
  TempDirGuard tmp("sub");
  org::OrgDocument doc = org::ParseOrg(
      "* USER Main task\n"
      ":PROPERTIES:\n"
      ":ID: n-u1\n"
      ":END:\n"
      "Delegate research.\n"
      "* ASSISTANT\n"
      ":PROPERTIES:\n"
      ":ID: n-a1\n"
      ":STATUS: running\n"
      ":END:\n");

  // Depth limit check directly on tool handler.
  {
    llm::ToolRegistry reg;
    llm::RegisterSubagentTools(reg);
    llm::ToolContext deep_ctx;
    deep_ctx.subagent_depth = llm::kMaxSubagentDepth;
    const auto res = reg.Execute(
        "invoke_subagent", R"({"role":"Deep","prompt":"nope"})", deep_ctx);
    REQUIRE(res.is_error);
    REQUIRE(res.content.find("maximum subagent nesting depth") !=
            std::string::npos);
  }

  std::string parent_saw_subagent_result;
  std::atomic<int> parent_calls{0};

  auto factory = [&](llm::WireProtocol) -> std::unique_ptr<llm::LlmProvider> {
    return std::make_unique<ScriptedProvider>(
        [&](const llm::ResolvedConfig&,
            const std::vector<llm::Message>& msgs,
            const std::function<bool()>&) -> llm::TurnResult {
          llm::TurnResult tr;
          // Detect whether this is the subagent turn or parent turn via prompt text.
          const bool is_sub =
              !msgs.empty() &&
              msgs.back().text.find("Find the answer") != std::string::npos;
          if (is_sub) {
            tr.stop_reason = llm::StopReason::EndTurn;
            tr.text = "Subagent result: 42";
            return tr;
          }
          const int c = parent_calls.fetch_add(1);
          if (c == 0) {
            tr.stop_reason = llm::StopReason::ToolUse;
            tr.tool_calls = {
                {"sub1", "invoke_subagent",
                 R"({"role":"Researcher","prompt":"Find the answer","readonly":true,"context_mode":"isolated"})"},
            };
            return tr;
          }
          for (const auto& m : msgs) {
            if (m.role == llm::Role::Tool && m.tool_call_id == "sub1") {
              parent_saw_subagent_result = m.text;
            }
          }
          tr.stop_reason = llm::StopReason::EndTurn;
          tr.text = "Parent finished with: " + parent_saw_subagent_result;
          return tr;
        });
  };

  llm::RunManager mgr([] {}, factory);

  llm::RunRequest req;
  req.assistant_node_id = "n-a1";
  req.target_node_id = "n-u1";
  req.config.provider_name = "mock";
  req.config.model = "mock-1";
  req.config.read_api_key_command = "echo test-key";
  llm::Message um;
  um.role = llm::Role::User;
  um.text = "Delegate research.";
  req.context.messages.push_back(std::move(um));
  req.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
  req.workspace_dir = tmp.path;
  req.generate_title = false;
  req.require_tool_approval = false;

  REQUIRE(mgr.StartRun(std::move(req)));

  std::unordered_map<std::string, uint64_t> active_subs;
  std::string spawned_user_id;
  std::string spawned_asst_id;
  bool parent_done = false;
  std::string parent_final_text;

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (!parent_done && std::chrono::steady_clock::now() < deadline) {
    for (const auto& s : mgr.DrainSubagentSpawns()) {
      std::string uid, aid, err;
      REQUIRE(llm::SpawnSubagentBranch(doc, s, uid, aid, &err));
      spawned_user_id = uid;
      spawned_asst_id = aid;
      llm::RunRequest sreq;
      sreq.assistant_node_id = aid;
      sreq.target_node_id = uid;
      sreq.config.provider_name = "mock";
      sreq.config.model = "mock-1";
      sreq.config.read_api_key_command = "echo test-key";
      llm::Message sm;
      sm.role = llm::Role::User;
      sm.text = s.prompt;
      sreq.context.messages.push_back(std::move(sm));
      sreq.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
      sreq.workspace_dir = tmp.path;
      sreq.generate_title = false;
      sreq.plan_mode = s.readonly;
      sreq.subagent_depth = s.depth;
      sreq.parent_run_id = s.parent_assistant_id;
      REQUIRE(mgr.StartRun(std::move(sreq)));
      active_subs[aid] = s.id;
    }
    for (const auto& u : mgr.DrainUpdates()) {
      if (!u.final_state.has_value()) continue;
      if (const auto it = active_subs.find(u.assistant_node_id);
          it != active_subs.end()) {
        mgr.ResolveSubagent(
            it->second,
            llm::ToolOutput{u.final_state->text, false, u.assistant_node_id, "",
                            true});
        active_subs.erase(it);
      } else if (u.assistant_node_id == "n-a1") {
        parent_done = true;
        parent_final_text = u.final_state->text;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  REQUIRE(parent_done);
  REQUIRE(parent_saw_subagent_result == "Subagent result: 42");
  REQUIRE(parent_final_text == "Parent finished with: Subagent result: 42");
  REQUIRE_FALSE(spawned_user_id.empty());
  const org::OrgNode* su = doc.Find(spawned_user_id);
  REQUIRE(su != nullptr);
  REQUIRE(su->collapsed);
  REQUIRE(org::GetProperty(*su, "THREAD").value_or("") == "new");
  REQUIRE(org::GetProperty(*su, "SUBAGENT").value_or("") == "t");
  REQUIRE(org::GetProperty(*su, "MODE").value_or("") == "plan");
  REQUIRE(doc.Find(spawned_asst_id) != nullptr);

  // Verify cascading cancellation from parent to child subagent.
  std::atomic<bool> child_saw_cancel{false};
  auto cancel_factory =
      [&](llm::WireProtocol) -> std::unique_ptr<llm::LlmProvider> {
    return std::make_unique<ScriptedProvider>(
        [&](const llm::ResolvedConfig&,
            const std::vector<llm::Message>& msgs,
            const std::function<bool()>& is_cancelled) -> llm::TurnResult {
          llm::TurnResult tr;
          if (!msgs.empty() && msgs.back().text == "SLOW_CHILD") {
            while (!is_cancelled()) {
              std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            child_saw_cancel.store(true, std::memory_order_release);
            tr.stop_reason = llm::StopReason::Cancelled;
            return tr;
          }
          tr.stop_reason = llm::StopReason::ToolUse;
          tr.tool_calls = {
              {"subc", "invoke_subagent",
               R"({"role":"Slow","prompt":"SLOW_CHILD"})"},
          };
          return tr;
        });
  };

  llm::RunManager cmgr([] {}, cancel_factory);
  llm::RunRequest preq;
  preq.assistant_node_id = "n-a1";
  preq.target_node_id = "n-u1";
  preq.config.provider_name = "mock";
  preq.config.model = "mock-1";
  preq.config.read_api_key_command = "echo test-key";
  llm::Message pm;
  pm.role = llm::Role::User;
  pm.text = "Spawn slow child";
  preq.context.messages.push_back(std::move(pm));
  preq.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
  preq.workspace_dir = tmp.path;
  preq.generate_title = false;
  REQUIRE(cmgr.StartRun(std::move(preq)));

  bool child_started = false;
  const auto cdeadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!child_started && std::chrono::steady_clock::now() < cdeadline) {
    for (const auto& s : cmgr.DrainSubagentSpawns()) {
      llm::RunRequest sreq;
      sreq.assistant_node_id = "n-child-c";
      sreq.target_node_id = "n-u1";
      sreq.config.provider_name = "mock";
      sreq.config.model = "mock-1";
      sreq.config.read_api_key_command = "echo test-key";
      llm::Message sm;
      sm.role = llm::Role::User;
      sm.text = s.prompt;
      sreq.context.messages.push_back(std::move(sm));
      sreq.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
      sreq.workspace_dir = tmp.path;
      sreq.generate_title = false;
      sreq.parent_run_id = s.parent_assistant_id;
      REQUIRE(cmgr.StartRun(std::move(sreq)));
      child_started = true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  REQUIRE(child_started);
  REQUIRE(cmgr.Cancel("n-a1"));
  // Wait for cascading cancel to reach child BEFORE CancelAllAndJoin().
  const auto cancel_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (!child_saw_cancel.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < cancel_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  REQUIRE(child_saw_cancel.load(std::memory_order_acquire));
  cmgr.CancelAllAndJoin();
}

TEST_CASE("RunManager read_secret masks .org log as ***** and scrubs follow-up run_command logs",
          "[phase6][secrets]") {
  TempDirGuard tmp("read_secret_run");
  const fs::path session_path = tmp.path / "session.org";
  org::OrgDocument doc = org::ParseOrg(
      "* Topic\n"
      "** USER Check balance\n"
      ":PROPERTIES:\n"
      ":ID: n-u1\n"
      ":END:\n"
      "Read secret and use it\n"
      "** ASSISTANT\n"
      ":PROPERTIES:\n"
      ":ID: n-a1\n"
      ":STATUS: running\n"
      ":END:\n");

  std::string model_received_secret;
  std::string model_received_cmd_out;
  int step_no = 0;

  auto factory = [&](llm::WireProtocol) -> std::unique_ptr<llm::LlmProvider> {
    return std::make_unique<ScriptedProvider>(
        [&](const llm::ResolvedConfig&,
            const std::vector<llm::Message>& msgs,
            const std::function<bool()>&) -> llm::TurnResult {
          ++step_no;
          llm::TurnResult tr;
          if (step_no == 1) {
            tr.stop_reason = llm::StopReason::ToolUse;
            tr.tool_calls = {
                {"call_sec", "read_secret",
                 R"({"command":"printf 'sk-ultra-secret-4242\\n'"})"},
            };
            return tr;
          }
          if (step_no == 2) {
            for (const auto& m : msgs) {
              if (m.role == llm::Role::Tool && m.tool_call_id == "call_sec") {
                model_received_secret = m.text;
              }
            }
            tr.stop_reason = llm::StopReason::ToolUse;
            tr.tool_calls = {
                {"call_cmd", "run_command",
                 R"({"command":"printf 'Authorization: Bearer sk-ultra-secret-4242\\n'"})"},
            };
            return tr;
          }
          for (const auto& m : msgs) {
            if (m.role == llm::Role::Tool && m.tool_call_id == "call_cmd") {
              model_received_cmd_out = m.text;
            }
          }
          tr.stop_reason = llm::StopReason::EndTurn;
          tr.text = "Done checking balance.";
          return tr;
        });
  };

  llm::RunManager mgr([] {}, factory);
  llm::RunRequest req;
  req.assistant_node_id = "n-a1";
  req.target_node_id = "n-u1";
  req.config.provider_name = "mock";
  req.config.model = "mock-1";
  req.config.read_api_key_command = "echo test-key";
  llm::Message um;
  um.role = llm::Role::User;
  um.text = "Read secret and use it";
  req.context.messages.push_back(std::move(um));
  req.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
  req.session_path = session_path;
  req.workspace_dir = tmp.path;
  req.generate_title = false;
  req.require_tool_approval = false;

  REQUIRE(mgr.StartRun(std::move(req)));

  std::vector<llm::CompletedStep> steps;
  bool finished = false;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  bool saw_read_secret_approval = false;
  while (!finished && std::chrono::steady_clock::now() < deadline) {
    if (const auto ap = mgr.PendingApproval()) {
      CHECK(ap->tool_name == "read_secret");
      saw_read_secret_approval = true;
      mgr.ResolveApproval(ap->id, llm::ApprovalDecision::AllowOnce);
    }
    for (auto& u : mgr.DrainUpdates()) {
      for (auto& st : u.completed_steps) {
        steps.push_back(std::move(st));
      }
      if (u.final_state.has_value()) {
        finished = true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  mgr.CancelAllAndJoin();

  REQUIRE(finished);
  CHECK(saw_read_secret_approval);
  REQUIRE(steps.size() == 2);
  // The active LLM turn actually received the secret so it could complete the task.
  CHECK(model_received_secret == "sk-ultra-secret-4242");
  CHECK(model_received_cmd_out.find("sk-ultra-secret-4242") != std::string::npos);

  // Step 1 persisted ToolNodeRecord for read_secret MUST contain ***** only!
  REQUIRE(steps[0].tools.size() == 1);
  const auto& sec_rec = steps[0].tools[0];
  CHECK(sec_rec.tool_name == "read_secret");
  CHECK(sec_rec.output == "*****");
  CHECK(sec_rec.artifact_rel_path.empty());
  CHECK(sec_rec.output.find("sk-ultra-secret-4242") == std::string::npos);

  // Step 2 persisted ToolNodeRecord for follow-up run_command MUST also scrub
  // the secret from args_json, summary, and output!
  REQUIRE(steps[1].tools.size() == 1);
  const auto& cmd_rec = steps[1].tools[0];
  CHECK(cmd_rec.tool_name == "run_command");
  CHECK(cmd_rec.args_json.find("sk-ultra-secret-4242") == std::string::npos);
  CHECK(cmd_rec.args_json.find("*****") != std::string::npos);
  CHECK(cmd_rec.summary.find("sk-ultra-secret-4242") == std::string::npos);
  CHECK(cmd_rec.output.find("sk-ultra-secret-4242") == std::string::npos);
  CHECK(cmd_rec.output.find("*****") != std::string::npos);
}

TEST_CASE("RunSecretScrubber scrubs multiline/KV/JSON secrets across replies, hooks, subagents, and mid-step cancel preserves checkpoints",
          "[phase6][secrets][scrubber]") {
  TempDirGuard tmp("scrub_full");
  const fs::path session_path = tmp.path / "session.org";
  const fs::path hook_log = tmp.path / "hook_payloads.log";
  org::OrgDocument doc = org::ParseOrg(
      "* Topic\n"
      "** USER Secret flow\n"
      ":PROPERTIES:\n"
      ":ID: n-u1\n"
      ":END:\n"
      "Check multiline secret\n"
      "** ASSISTANT\n"
      ":PROPERTIES:\n"
      ":ID: n-a1\n"
      ":STATUS: running\n"
      ":END:\n");

  const std::string line1 = "primary-secret-alpha";
  const std::string line2 = "secondary-secret-beta";
  const std::string kv_val = R"(quote"and\slash-secret)";

  int step_no = 0;
  auto factory = [&](llm::WireProtocol) -> std::unique_ptr<llm::LlmProvider> {
    return std::make_unique<ScriptedProvider>(
        [&](const llm::ResolvedConfig&,
            const std::vector<llm::Message>& msgs,
            const std::function<bool()>&) -> llm::TurnResult {
          if (!msgs.empty() && msgs.back().text == "CHILD_ECHO") {
            llm::TurnResult ctr;
            ctr.stop_reason = llm::StopReason::EndTurn;
            ctr.text = "Child leaked " + line2 + " and " + kv_val;
            return ctr;
          }
          ++step_no;
          llm::TurnResult tr;
          if (step_no == 1) {
            tr.stop_reason = llm::StopReason::ToolUse;
            tr.tool_calls = {
                {"c_sec", "read_secret",
                 R"({"command":"printf 'primary-secret-alpha\nsecondary-secret-beta\nAPI_KEY=\"quote\"and\\slash-secret\"\n'"})"},
            };
            return tr;
          }
          if (step_no == 2) {
            tr.stop_reason = llm::StopReason::ToolUse;
            tr.tool_calls = {
                {"c_sub", "invoke_subagent",
                 R"({"role":"Helper","prompt":"CHILD_ECHO"})"},
            };
            return tr;
          }
          tr.stop_reason = llm::StopReason::EndTurn;
          tr.thinking = "Thought about " + line2 + " and " + kv_val;
          tr.text = "Final echoed " + line1 + " / " + line2 + " / " + kv_val;
          return tr;
        });
  };

  util::HookSpec post_hook;
  post_hook.name = "log_post";
  post_hook.event = "post_tool";
  post_hook.command = "cat >> '" + hook_log.string() + "'; echo '' >> '" +
                      hook_log.string() + "'";

  util::HookSpec finish_hook;
  finish_hook.name = "log_finish";
  finish_hook.event = "on_finish";
  finish_hook.command = "cat >> '" + hook_log.string() + "'; echo '' >> '" +
                        hook_log.string() + "'";

  llm::RunManager mgr([] {}, factory);
  llm::RunRequest req;
  req.assistant_node_id = "n-a1";
  req.target_node_id = "n-u1";
  req.config.provider_name = "mock";
  req.config.model = "mock-1";
  req.config.read_api_key_command = "echo api-key-should-scrub-999";
  llm::Message um;
  um.role = llm::Role::User;
  um.text = "Go";
  req.context.messages.push_back(std::move(um));
  req.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
  req.session_path = session_path;
  req.workspace_dir = tmp.path;
  req.generate_title = false;
  req.require_tool_approval = false;
  req.hooks = {post_hook, finish_hook};
  REQUIRE(mgr.StartRun(std::move(req)));

  std::optional<llm::RunFinal> parent_fin;
  std::optional<llm::RunFinal> child_fin;
  std::unordered_map<std::string, uint64_t> active_subs;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(6);
  while (!parent_fin.has_value() && std::chrono::steady_clock::now() < deadline) {
    if (const auto ap = mgr.PendingApproval()) {
      CHECK(ap->tool_name == "read_secret");
      mgr.ResolveApproval(ap->id, llm::ApprovalDecision::AllowOnce);
    }
    for (const auto& s : mgr.DrainSubagentSpawns()) {
      llm::RunRequest sreq;
      sreq.assistant_node_id = "n-sub-1";
      sreq.target_node_id = "n-u1";
      sreq.config.provider_name = "mock";
      sreq.config.model = "mock-1";
      sreq.config.read_api_key_command = "echo api-key-should-scrub-999";
      llm::Message sm;
      sm.role = llm::Role::User;
      sm.text = s.prompt;
      sreq.context.messages.push_back(std::move(sm));
      sreq.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
      sreq.session_path = session_path;
      sreq.workspace_dir = tmp.path;
      sreq.generate_title = false;
      sreq.require_tool_approval = false;
      sreq.parent_run_id = s.parent_assistant_id;
      REQUIRE(mgr.StartRun(std::move(sreq)));
      active_subs["n-sub-1"] = s.id;
    }
    for (auto& u : mgr.DrainUpdates()) {
      if (!u.final_state.has_value()) continue;
      if (auto it = active_subs.find(u.assistant_node_id);
          it != active_subs.end()) {
        child_fin = u.final_state;
        mgr.ResolveSubagent(
            it->second,
            llm::ToolOutput{u.final_state->text, false, u.assistant_node_id, "",
                            true});
        active_subs.erase(it);
      } else if (u.assistant_node_id == "n-a1") {
        parent_fin = u.final_state;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  mgr.CancelAllAndJoin();

  REQUIRE(parent_fin.has_value());
  REQUIRE(child_fin.has_value());
  // Parent final thinking and text scrubbed of all multiline & KV variants.
  CHECK(parent_fin->thinking.find(line2) == std::string::npos);
  CHECK(parent_fin->thinking.find(kv_val) == std::string::npos);
  CHECK(parent_fin->text.find(line1) == std::string::npos);
  CHECK(parent_fin->text.find(line2) == std::string::npos);
  CHECK(parent_fin->text.find(kv_val) == std::string::npos);
  CHECK(parent_fin->text.find("*****") != std::string::npos);
  // Child subagent inherited parent scrubber -> child output also scrubbed!
  CHECK(child_fin->text.find(line2) == std::string::npos);
  CHECK(child_fin->text.find(kv_val) == std::string::npos);
  CHECK(child_fin->text.find("*****") != std::string::npos);
  // Hook payloads on disk must contain zero leaked secrets.
  if (fs::exists(hook_log)) {
    std::ifstream in(hook_log);
    std::string hooked((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
    CHECK(hooked.find(line1) == std::string::npos);
    CHECK(hooked.find(line2) == std::string::npos);
    CHECK(hooked.find(kv_val) == std::string::npos);
    CHECK(hooked.find("api-key-should-scrub-999") == std::string::npos);
  }

  // Mid-step cancellation after write_file (tool 1) during slow run_command (tool 2)
  // MUST flush tool 1's ToolNodeRecord & checkpoint_id!
  auto cancel_step_factory =
      [&](llm::WireProtocol) -> std::unique_ptr<llm::LlmProvider> {
    return std::make_unique<ScriptedProvider>(
        [&](const llm::ResolvedConfig&, const std::vector<llm::Message>&,
            const std::function<bool()>&) -> llm::TurnResult {
          llm::TurnResult tr;
          tr.stop_reason = llm::StopReason::ToolUse;
          tr.tool_calls = {
              {"t_write", "write_file",
               R"({"path":"created_before_cancel.txt","content":"hello\n"})"},
              {"t_sleep", "run_command", R"({"command":"sleep 10"})"},
          };
          return tr;
        });
  };
  llm::RunManager cmgr([] {}, cancel_step_factory);
  llm::RunRequest creq;
  creq.assistant_node_id = "n-cancel-step";
  creq.target_node_id = "n-u1";
  creq.config.provider_name = "mock";
  creq.config.model = "mock-1";
  creq.config.read_api_key_command = "echo test-key";
  creq.context.messages.push_back(llm::Message{llm::Role::User, "Run two tools",
                                               {}, {}, {}, {}, false});
  creq.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
  creq.session_path = session_path;
  creq.workspace_dir = tmp.path;
  creq.generate_title = false;
  creq.require_tool_approval = false;
  REQUIRE(cmgr.StartRun(std::move(creq)));

  const auto file_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(4);
  while (!fs::exists(tmp.path / "created_before_cancel.txt") &&
         std::chrono::steady_clock::now() < file_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  REQUIRE(fs::exists(tmp.path / "created_before_cancel.txt"));
  // Give tool 2 a moment to start, then cancel mid-step.
  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  REQUIRE(cmgr.Cancel("n-cancel-step"));

  std::vector<llm::CompletedStep> cancelled_steps;
  std::optional<llm::RunFinal> cancel_fin;
  const auto cfin_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(4);
  while (!cancel_fin.has_value() &&
         std::chrono::steady_clock::now() < cfin_deadline) {
    for (auto& u : cmgr.DrainUpdates()) {
      for (auto& st : u.completed_steps) {
        cancelled_steps.push_back(std::move(st));
      }
      if (u.final_state.has_value()) {
        cancel_fin = std::move(u.final_state);
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  cmgr.CancelAllAndJoin();
  REQUIRE(cancel_fin.has_value());
  CHECK(cancel_fin->status == org::NodeStatus::Cancelled);
  REQUIRE_FALSE(cancelled_steps.empty());
  bool saw_write_cp = false;
  for (const auto& st : cancelled_steps) {
    for (const auto& t : st.tools) {
      if (t.tool_name == "write_file" && !t.checkpoint_id.empty()) {
        saw_write_cp = true;
      }
    }
  }
  CHECK(saw_write_cp);
}

TEST_CASE("RunManager in Dangerous mode executes mutating tools without approval prompts while enforcing deny rules",
          "[phase6][dangerous]") {
  TempDirGuard tmp("dangerous_run");
  const fs::path session_path = tmp.path / "session.org";
  org::OrgDocument doc = org::ParseOrg(
      "* USER Auto edit and run\n"
      ":PROPERTIES:\n"
      ":ID: n-u1\n"
      ":END:\n"
      "Create file and run command\n"
      "** ASSISTANT\n"
      ":PROPERTIES:\n"
      ":ID: n-a1\n"
      ":STATUS: running\n"
      ":END:\n");

  const llm::GlobalConfig gcfg = llm::ParseGlobalConfig(
      "* Permissions\n"
      "- ask  :: write_file, edit_file, run_command\n"
      "- deny :: run_command \"rm -rf *\"\n");

  int step_no = 0;
  std::atomic<bool> saw_deny_error{false};
  auto factory = [&](llm::WireProtocol) -> std::unique_ptr<llm::LlmProvider> {
    return std::make_unique<ScriptedProvider>(
        [&](const llm::ResolvedConfig&,
            const std::vector<llm::Message>& msgs,
            const std::function<bool()>&) -> llm::TurnResult {
          ++step_no;
          llm::TurnResult tr;
          if (step_no == 1) {
            tr.stop_reason = llm::StopReason::ToolUse;
            tr.tool_calls = {
                {"c1", "write_file",
                 R"({"path":"auto_ok.txt","content":"written without prompt\n"})"},
                {"c2", "run_command", R"({"command":"echo auto-cmd-ok"})"},
                {"c3", "run_command", R"({"command":"rm -rf /tmp/should-deny"})"},
            };
            return tr;
          }
          for (const auto& m : msgs) {
            if (m.role == llm::Role::Tool && m.tool_call_id == "c3" &&
                m.is_tool_error) {
              saw_deny_error.store(true, std::memory_order_release);
            }
          }
          tr.stop_reason = llm::StopReason::EndTurn;
          tr.text = "Done dangerous turn.";
          return tr;
        });
  };

  llm::RunManager mgr([] {}, factory);
  llm::RunRequest req;
  req.assistant_node_id = "n-a1";
  req.target_node_id = "n-u1";
  req.config.provider_name = "mock";
  req.config.model = "mock-1";
  req.config.read_api_key_command = "echo test-key";
  req.context.messages.push_back(llm::Message{
      llm::Role::User, "Run tools", {}, {}, {}, {}, false});
  req.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
  req.session_path = session_path;
  req.workspace_dir = tmp.path;
  req.generate_title = false;
  req.require_tool_approval = true;
  req.tool_approval_mode = llm::ToolApprovalMode::Auto;
  req.policy = llm::PolicyEngine::FromGlobalConfig(gcfg);
  REQUIRE(mgr.StartRun(std::move(req)));

  bool saw_prompt = false;
  std::optional<llm::RunFinal> fin;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!fin.has_value() && std::chrono::steady_clock::now() < deadline) {
    if (mgr.PendingApproval().has_value()) {
      saw_prompt = true;
    }
    for (auto& u : mgr.DrainUpdates()) {
      if (u.final_state.has_value()) {
        fin = std::move(u.final_state);
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  mgr.CancelAllAndJoin();

  CHECK_FALSE(saw_prompt);
  REQUIRE(fin.has_value());
  CHECK(fin->status == org::NodeStatus::Done);
  CHECK(fs::exists(tmp.path / "auto_ok.txt"));
  CHECK(saw_deny_error.load(std::memory_order_acquire));
}

TEST_CASE("RunSecretScrubber::AppendAndScrub masks secrets split across SSE chunks",
          "[llm][secret][streaming]") {
  llm::detail::RunSecretScrubber empty_scrubber;
  std::string plain;
  empty_scrubber.AppendAndScrub(plain, "hello ");
  empty_scrubber.AppendAndScrub(plain, "world");
  CHECK(plain == "hello world");

  llm::detail::RunSecretScrubber scrubber;
  scrubber.Register("API_TOKEN=sk-super-secret-987654\n");
  std::string buf;
  for (std::string_view tok : {"prefix text ", "token is sk-sup",
                               "er-sec", "ret-9876", "54 and suffix"}) {
    scrubber.AppendAndScrub(buf, tok);
  }
  CHECK(buf == "prefix text token is ***** and suffix");
  CHECK(buf.find("sk-super-secret") == std::string::npos);
}
