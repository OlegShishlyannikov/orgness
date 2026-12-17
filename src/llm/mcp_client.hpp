#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "llm/config.hpp"
#include "llm/global_config.hpp"
#include "llm/tools.hpp"

namespace orgness::llm {

enum class McpTransport {
  Stdio,
  Http,
};

enum class McpApprovalPolicy {
  Ask,
  ReadOnly,
  Auto,
};

struct McpServerConfig {
  std::string name;
  McpTransport transport = McpTransport::Stdio;
  std::string command;
  std::string url;
  std::string read_api_key_command;
  McpApprovalPolicy approval = McpApprovalPolicy::Ask;
  int timeout_sec = 30;

  bool operator==(const McpServerConfig& o) const = default;
};

struct McpDiscoveredTool {
  std::string server_name;
  std::string tool_name;
  std::string registered_name;  // mcp__<sanitized_server>__<sanitized_tool>
  std::string description;
  nlohmann::json input_schema;
  bool requires_approval = true;
  bool is_mutating = true;
};

std::vector<McpServerConfig> ParseMcpServerConfigs(const GlobalConfig& cfg);
std::string SanitizeMcpToken(std::string_view raw);

class McpClient {
 public:
  McpClient(McpServerConfig cfg, SecretCache* secret_cache = nullptr);
  ~McpClient();

  McpClient(const McpClient&) = delete;
  McpClient& operator=(const McpClient&) = delete;

  bool Connect(std::string* error_out = nullptr);
  bool ListTools(std::vector<McpDiscoveredTool>& out,
                 std::string* error_out = nullptr);
  ToolOutput CallTool(
      std::string_view tool_name,
      const nlohmann::json& arguments,
      const std::function<bool()>& is_cancelled = {},
      const std::function<void(std::string_view)>& register_secret = {});
  void Close();

  const McpServerConfig& Config() const { return cfg_; }
  bool IsConnected() const { return connected_.load(std::memory_order_acquire); }

 private:
  void CleanupChildLocked();
  bool SendJsonRpc(
      const nlohmann::json& req,
      nlohmann::json& resp_out,
      const std::function<bool()>& is_cancelled,
      std::string* error_out,
      const std::function<void(std::string_view)>& register_secret = {});
  bool SendJsonRpcStdio(const nlohmann::json& req,
                        nlohmann::json& resp_out,
                        const std::function<bool()>& is_cancelled,
                        std::string* error_out);
  bool SendJsonRpcHttp(
      const nlohmann::json& req,
      nlohmann::json& resp_out,
      const std::function<bool()>& is_cancelled,
      std::string* error_out,
      const std::function<void(std::string_view)>& register_secret = {});
  bool SendNotification(const nlohmann::json& notif);

  McpServerConfig cfg_;
  SecretCache* secret_cache_ = nullptr;
  std::atomic<bool> connected_{false};
  std::mutex rpc_mu_;
  uint64_t next_id_ = 1;

  // Stdio state.
  pid_t child_pid_ = -1;
  int stdin_fd_ = -1;
  int stdout_fd_ = -1;
  int stderr_fd_ = -1;
  std::string read_buf_;
  std::thread stderr_thread_;

  // Streamable HTTP state.
  std::string http_session_id_;
};

class McpManager {
 public:
  McpManager() = default;
  ~McpManager();

  McpManager(const McpManager&) = delete;
  McpManager& operator=(const McpManager&) = delete;

  // Synchronizes MCP servers & dynamically registered mcp__* tools with cfg.
  // Fast no-op when cfg.mcp_servers has not changed since the last sync.
  void SyncFromConfig(const GlobalConfig& cfg,
                      ToolRegistry& registry,
                      SecretCache* secret_cache,
                      std::vector<std::string>* errors_out = nullptr);

  void ShutdownAll();

 private:
  std::mutex mu_;
  std::vector<McpServerConfig> last_configs_;
  bool last_sync_had_error_ = false;
  std::chrono::steady_clock::time_point last_sync_time_{};
  std::unordered_map<std::string, std::shared_ptr<McpClient>> clients_;
};

}  // namespace orgness::llm
