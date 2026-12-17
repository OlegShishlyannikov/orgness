#include <catch2/catch_test_macros.hpp>

#include "llm/bg_process.hpp"
#include "llm/global_config.hpp"
#include "llm/runner.hpp"
#include "llm/tools.hpp"
#include "llm/web_tools.hpp"
#include "org/document.hpp"
#include "org/parser.hpp"
#include "org/schedule.hpp"
#include "util/hooks.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace orgness;

namespace {

struct TempDirGuard {
  fs::path path;
  explicit TempDirGuard(std::string_view tag) {
    const auto now =
        std::chrono::steady_clock::now().time_since_epoch().count();
    path = fs::temp_directory_path() /
           ("orgness_p5_" + std::string(tag) + "_" + std::to_string(now) +
            "_" + std::to_string(::getpid()));
    fs::create_directories(path);
  }
  ~TempDirGuard() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

struct LoopbackHttpServer {
  int listen_fd = -1;
  uint16_t port = 0;
  std::atomic<bool> stop{false};
  std::thread th;

  using Handler = std::function<std::pair<std::string, std::string>(
      const std::string& req)>;

  explicit LoopbackHttpServer(Handler handler) {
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

    th = std::thread([this, handler = std::move(handler)]() {
      while (!stop.load(std::memory_order_acquire)) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        timeval tv{0, 50000};
        const int sr = ::select(listen_fd + 1, &rfds, nullptr, nullptr, &tv);
        if (sr <= 0) continue;
        const int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) continue;
        timeval rtv{2, 0};
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
        char buf[4096];
        const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
        std::string req = (n > 0) ? std::string(buf, static_cast<size_t>(n))
                                  : std::string{};
        auto [ctype, body] = handler(req);
        std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: " + ctype +
                           "\r\nContent-Length: " +
                           std::to_string(body.size()) +
                           "\r\nConnection: close\r\n\r\n" + body;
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

  ~LoopbackHttpServer() {
    stop.store(true, std::memory_order_release);
    if (th.joinable()) th.join();
    if (listen_fd >= 0) ::close(listen_fd);
  }
};

class ScriptedProvider : public llm::LlmProvider {
 public:
  using StepFn = std::function<llm::TurnResult(
      int call_idx, const std::vector<llm::Message>& messages)>;

  explicit ScriptedProvider(StepFn fn) : fn_(std::move(fn)) {}

  llm::TurnResult StreamTurn(
      const llm::ResolvedConfig&,
      std::string_view,
      std::string_view,
      const std::vector<llm::Message>& messages,
      const std::vector<llm::ToolSpec>&,
      const std::function<bool()>&,
      const std::function<void(const llm::StreamEvent&)>&) override {
    return fn_(calls_++, messages);
  }

 private:
  StepFn fn_;
  int calls_ = 0;
};

}  // namespace

TEST_CASE("Hooks: parse config, sync pre_tool exit 2 blocks, async returns fast",
          "[phase5][hooks]") {
  TempDirGuard tmp("hooks");
  const fs::path marker = tmp.path / "hook_seen.txt";
  const fs::path async_marker = tmp.path / "async_done.txt";

  const std::string cfg_org =
      "* Hooks\n"
      "** guard\n"
      ":PROPERTIES:\n"
      ":EVENT: pre_tool\n"
      ":COMMAND: echo 'blocked by test guard'; exit 2\n"
      ":END:\n"
      "** logger\n"
      ":PROPERTIES:\n"
      ":EVENT: post_tool\n"
      ":COMMAND: cat > \"" +
      marker.string() +
      "\"\n"
      ":END:\n"
      "** notifier\n"
      ":PROPERTIES:\n"
      ":EVENT: on_finish\n"
      ":ASYNC: true\n"
      ":COMMAND: sleep 0.15 && echo \"$ORGNESS_EVENT\" > \"" +
      async_marker.string() +
      "\"\n"
      ":END:\n";

  const llm::GlobalConfig gcfg = llm::ParseGlobalConfig(cfg_org);
  const auto hooks = util::ParseHooksFromConfig(gcfg);
  REQUIRE(hooks.size() == 3);

  // pre_tool exit 2 blocks.
  const auto pre = util::RunHooks(hooks, "pre_tool", {{"tool", "run_command"}});
  REQUIRE(pre.blocked);
  REQUIRE(pre.message.find("blocked by test guard") != std::string::npos);

  // post_tool receives JSON on stdin.
  const auto post = util::RunHooks(hooks, "post_tool", {{"ok", true}});
  REQUIRE_FALSE(post.blocked);
  {
    std::ifstream in(marker);
    std::string body((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    REQUIRE(body.find("\"ok\":true") != std::string::npos);
  }

  // on_finish async returns promptly before sleep completes.
  const auto t0 = std::chrono::steady_clock::now();
  const auto fin = util::RunHooks(hooks, "on_finish", {{"status", "done"}});
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count();
  REQUIRE_FALSE(fin.blocked);
  REQUIRE(elapsed_ms < 120);

  // Wait up to 1s for async marker file.
  bool saw_async = false;
  for (int i = 0; i < 40; ++i) {
    if (fs::exists(async_marker)) {
      saw_async = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
  REQUIRE(saw_async);
}

TEST_CASE("BgProcessManager and live streaming run_command",
          "[phase5][bg][streaming]") {
  TempDirGuard tmp("bg");
  llm::BgProcessManager mgr;
  llm::ToolRegistry reg;
  llm::RegisterFileTools(reg);
  llm::RegisterBgProcessTools(reg, &mgr);

  llm::ToolContext ctx;
  ctx.workspace_dir = tmp.path;
  ctx.bg_processes = &mgr;

  // Foreground streaming via on_progress.
  std::string streamed;
  ctx.on_progress = [&](std::string_view chunk) { streamed.append(chunk); };
  const auto fg = reg.Execute(
      "run_command", R"({"command":"echo line1; echo line2"})", ctx);
  REQUIRE_FALSE(fg.is_error);
  REQUIRE(streamed.find("line1") != std::string::npos);
  REQUIRE(streamed.find("line2") != std::string::npos);

  // Background start -> bg_output -> bg_stop.
  ctx.on_progress = {};
  const auto started = reg.Execute(
      "run_command",
      R"({"command":"echo bg-hello; sleep 10","background":true})", ctx);
  REQUIRE_FALSE(started.is_error);
  REQUIRE(started.content.find("bg-1") != std::string::npos);

  // Wait briefly for echo output to be read into ring buffer.
  std::string out_text;
  for (int i = 0; i < 40; ++i) {
    const auto polled = reg.Execute("bg_output", R"({"id":"bg-1"})", ctx);
    REQUIRE_FALSE(polled.is_error);
    out_text = polled.content;
    if (out_text.find("bg-hello") != std::string::npos) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  REQUIRE(out_text.find("bg-hello") != std::string::npos);
  REQUIRE(out_text.find("status: running") != std::string::npos);

  const auto stopped = reg.Execute("bg_stop", R"({"id":"bg-1"})", ctx);
  REQUIRE_FALSE(stopped.is_error);
  const auto after = reg.Execute("bg_output", R"({"id":"bg-1"})", ctx);
  REQUIRE(after.content.find("status: exited") != std::string::npos);
}

TEST_CASE("Web tools: HTML cleanup, SSRF blocking, loopback fetch & search",
          "[phase5][web]") {
  const std::string clean = llm::HtmlToCleanText(
      "<html><head><style>body{color:red}</style>"
      "<script>alert(1)</script></head>"
      "<body><h1>Hello &amp; Welcome</h1>"
      "<p>A &lt; B &quot;quoted&quot;</p>"
      "<ul><li>Item 1</li><li>Item 2</li></ul></body></html>");
  REQUIRE(clean.find("alert") == std::string::npos);
  REQUIRE(clean.find("color:red") == std::string::npos);
  REQUIRE(clean.find("Hello & Welcome") != std::string::npos);
  REQUIRE(clean.find("A < B \"quoted\"") != std::string::npos);
  REQUIRE(clean.find("- Item 1") != std::string::npos);

  // SSRF defense.
  REQUIRE(llm::IsBlockedWebUrl("file:///etc/passwd"));
  REQUIRE(llm::IsBlockedWebUrl("http://localhost:8080/secret"));
  REQUIRE(llm::IsBlockedWebUrl("http://localhost./secret"));
  REQUIRE(llm::IsBlockedWebUrl("http://127.0.0.1/admin"));
  REQUIRE(llm::IsBlockedWebUrl("http://10.0.0.5/internal"));
  REQUIRE(llm::IsBlockedWebUrl("http://169.254.169.254/latest/meta-data"));
  REQUIRE(llm::IsBlockedWebUrl("http://192.168.1.1/"));
  REQUIRE(llm::IsBlockedWebUrl("http://198.18.0.1/"));
  REQUIRE(llm::IsBlockedWebUrl("http://[::1]/"));
  REQUIRE(llm::IsBlockedWebUrl("http://[::ffff:127.0.0.1]/"));
  REQUIRE(llm::IsBlockedWebUrl("http://[::ffff:169.254.169.254]/latest/meta-data"));
  REQUIRE(llm::IsBlockedWebUrl("http://[64:ff9b::127.0.0.1]/"));
  REQUIRE(llm::IsBlockedWebUrl("http://nonexistent.invalid.test.localdomain/"));
  REQUIRE_FALSE(llm::IsBlockedWebUrl("http://127.0.0.1:9999/ok",
                                     /*allow_loopback=*/true));

  LoopbackHttpServer srv([](const std::string& req) {
    if (req.find("POST /tavily") != std::string::npos) {
      return std::make_pair(
          std::string("application/json"),
          std::string(R"({"results":[{"title":"C++ Ref","url":"https://cppreference.com","content":"Reference docs"}]})"));
    }
    if (req.find("GET /search?format=json") != std::string::npos) {
      return std::make_pair(
          std::string("application/json"),
          std::string(R"({"results":[{"title":"SearX Hit","url":"https://example.org","content":"Local search"}]})"));
    }
    return std::make_pair(
        std::string("text/html"),
        std::string("<html><body><p>Loopback &amp; OK</p></body></html>"));
  });

  llm::SecretCache sc;
  llm::ToolRegistry reg;
  const std::string base = "http://127.0.0.1:" + std::to_string(srv.port);
  std::string provider_mode = "tavily";
  llm::RegisterWebTools(
      reg, &sc,
      [&]() {
        const std::string src =
            provider_mode == "tavily"
                ? ("* WebSearch\n:PROPERTIES:\n:PROVIDER: tavily\n:BASE_URL: " +
                   base + "/tavily\n:END:\n")
                : ("* WebSearch\n:PROPERTIES:\n:PROVIDER: searxng\n:BASE_URL: " +
                   base + "\n:END:\n");
        return llm::ParseGlobalConfig(src);
      },
      /*allow_loopback_for_tests=*/true);

  llm::ToolContext ctx;
  const auto fetched =
      reg.Execute("web_fetch", nlohmann::json{{"url", base + "/page"}}.dump(),
                  ctx);
  REQUIRE_FALSE(fetched.is_error);
  REQUIRE(fetched.content.find("Loopback & OK") != std::string::npos);

  const auto tavily = reg.Execute("web_search", R"({"query":"std::vector"})",
                                  ctx);
  REQUIRE_FALSE(tavily.is_error);
  REQUIRE(tavily.content.find("[[https://cppreference.com][C++ Ref]]") !=
          std::string::npos);

  provider_mode = "searxng";
  const auto searx = reg.Execute("web_search", R"({"query":"org mode"})", ctx);
  REQUIRE_FALSE(searx.is_error);
  REQUIRE(searx.content.find("[[https://example.org][SearX Hit]]") !=
          std::string::npos);
}

TEST_CASE("RunManager: parallel read tools, ask_question, Org mutations & pre_tool block",
          "[phase5][runner]") {
  TempDirGuard tmp("runner");
  {
    std::ofstream(tmp.path / "a.txt") << "alpha";
    std::ofstream(tmp.path / "b.txt") << "beta";
    std::ofstream(tmp.path / "c.txt") << "gamma";
  }

  org::OrgDocument doc = org::ParseOrg(
      "* USER Hello\n"
      ":PROPERTIES:\n"
      ":ID: n-u1\n"
      ":END:\n"
      "Start\n"
      "* ASSISTANT\n"
      ":PROPERTIES:\n"
      ":ID: n-a1\n"
      ":STATUS: running\n"
      ":END:\n");

  std::vector<std::string> observed_tool_order;
  std::string observed_question_reply;
  std::string observed_hook_block;
  std::string created_todo_id;

  auto factory = [&](llm::WireProtocol) -> std::unique_ptr<llm::LlmProvider> {
    return std::make_unique<ScriptedProvider>(
        [&](int call_idx,
            const std::vector<llm::Message>& msgs) -> llm::TurnResult {
          llm::TurnResult tr;
          if (call_idx == 0) {
            // Batch of 3 parallel-safe read_file calls.
            tr.stop_reason = llm::StopReason::ToolUse;
            tr.tool_calls = {
                {"c1", "read_file", R"({"path":"a.txt"})"},
                {"c2", "read_file", R"({"path":"b.txt"})"},
                {"c3", "read_file", R"({"path":"c.txt"})"},
            };
            return tr;
          }
          if (call_idx == 1) {
            for (const auto& m : msgs) {
              if (m.role == llm::Role::Tool && m.tool_name == "read_file") {
                observed_tool_order.push_back(m.tool_call_id + ":" + m.text);
              }
            }
            tr.stop_reason = llm::StopReason::ToolUse;
            tr.tool_calls = {
                {"q1", "ask_question",
                 R"({"question":"Pick DB?","options":["SQLite","Postgres"]})"},
                {"m1", "org_add_todo",
                 R"({"parent_id":"n-u1","title":"Ship Phase 5","scheduled":"<2027-01-10 Sun 09:00>"})"},
                {"r1", "run_command", R"({"command":"echo blocked"})"},
            };
            return tr;
          }
          for (const auto& m : msgs) {
            if (m.role == llm::Role::Tool && m.tool_call_id == "q1") {
              observed_question_reply = m.text;
            } else if (m.role == llm::Role::Tool && m.tool_call_id == "r1") {
              observed_hook_block = m.text;
            } else if (m.role == llm::Role::Tool && m.tool_call_id == "m1") {
              // Extract created id from "created TODO node [<id>] ..."
              const size_t lb = m.text.find('[');
              const size_t rb = m.text.find(']', lb == std::string::npos ? 0 : lb);
              if (lb != std::string::npos && rb != std::string::npos &&
                  rb > lb + 1) {
                created_todo_id = m.text.substr(lb + 1, rb - lb - 1);
              }
            }
          }
          if (call_idx == 2 && !created_todo_id.empty()) {
            tr.stop_reason = llm::StopReason::ToolUse;
            tr.tool_calls = {
                {"m2", "org_set_status",
                 nlohmann::json{{"node_id", created_todo_id},
                                {"keyword", "DONE"}}
                     .dump()},
            };
            return tr;
          }
          tr.stop_reason = llm::StopReason::EndTurn;
          tr.text = "All done.";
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
  llm::Message user_msg;
  user_msg.role = llm::Role::User;
  user_msg.text = "Go";
  req.context.messages.push_back(std::move(user_msg));
  req.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
  req.workspace_dir = tmp.path;
  req.generate_title = false;
  req.require_tool_approval = false;
  util::HookSpec block_cmd;
  block_cmd.name = "block-run-cmd";
  block_cmd.event = "pre_tool";
  block_cmd.command =
      "if [ \"$ORGNESS_TOOL\" = \"run_command\" ]; then echo 'denied-by-hook'; exit 2; fi";
  req.hooks.push_back(block_cmd);

  REQUIRE(mgr.StartRun(std::move(req)));

  bool finished = false;
  std::optional<llm::RunFinal> final_state;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (!finished && std::chrono::steady_clock::now() < deadline) {
    if (const auto pq = mgr.PendingQuestion(); pq.has_value()) {
      REQUIRE(pq->question == "Pick DB?");
      llm::QuestionAnswer ans;
      ans.selected_options = {"Postgres"};
      mgr.ResolveQuestion(pq->id, std::move(ans));
    }
    for (const auto& mut : mgr.DrainOrgMutations()) {
      mgr.ResolveOrgMutation(mut.id, llm::ApplyOrgMutation(doc, mut));
    }
    for (const auto& u : mgr.DrainUpdates()) {
      if (u.final_state.has_value()) {
        final_state = u.final_state;
        finished = true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  REQUIRE(finished);
  REQUIRE(final_state.has_value());
  REQUIRE(final_state->status == org::NodeStatus::Done);
  REQUIRE(final_state->text == "All done.");

  // Parallel batch preserved exact order.
  REQUIRE(observed_tool_order.size() == 3);
  REQUIRE(observed_tool_order[0].find("c1:") == 0);
  REQUIRE(observed_tool_order[0].find("alpha") != std::string::npos);
  REQUIRE(observed_tool_order[1].find("c2:") == 0);
  REQUIRE(observed_tool_order[1].find("beta") != std::string::npos);
  REQUIRE(observed_tool_order[2].find("c3:") == 0);
  REQUIRE(observed_tool_order[2].find("gamma") != std::string::npos);

  // ask_question answer delivered to model.
  REQUIRE(observed_question_reply.find("Postgres") != std::string::npos);

  // pre_tool hook blocked run_command.
  REQUIRE(observed_hook_block.find("denied-by-hook") != std::string::npos);

  // Org mutations created the TODO node, scheduled it, and transitioned to DONE.
  REQUIRE_FALSE(created_todo_id.empty());
  const org::OrgNode* created = doc.Find(created_todo_id);
  REQUIRE(created != nullptr);
  REQUIRE(created->title == "DONE Ship Phase 5");
  const auto plan = org::ExtractNodePlanning(doc, *created);
  REQUIRE(plan.scheduled.has_value());
}
