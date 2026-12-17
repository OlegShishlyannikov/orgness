#pragma once

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "llm/tools.hpp"

namespace orgness::llm {

struct BgProcessInfo {
  std::string id;
  std::string command;
  int pid = 0;
  bool running = false;
  int exit_code = 0;
  std::string output;
};

class BgProcessManager {
 public:
  BgProcessManager() = default;
  ~BgProcessManager();

  BgProcessManager(const BgProcessManager&) = delete;
  BgProcessManager& operator=(const BgProcessManager&) = delete;

  // Starts a background command inside workspace_dir (optionally sandboxed).
  // Returns process id or empty string on error (with error_out set).
  std::string Start(const std::filesystem::path& workspace_dir,
                    const std::string& command,
                    std::string_view sandbox_mode,
                    std::string* error_out = nullptr);

  bool GetStatus(std::string_view id, BgProcessInfo& out) const;
  std::vector<BgProcessInfo> List() const;
  bool Stop(std::string_view id);
  void StopAll();

 private:
  struct Entry {
    std::string id;
    std::string command;
    pid_t pid = -1;
    std::atomic<bool> running{false};
    std::atomic<int> exit_code{0};
    mutable std::mutex mu;
    std::condition_variable exit_cv;
    bool reaped = false;
    std::mutex sig_mu;
    std::mutex join_mu;
    std::string ring_buf;
    std::thread reader;
  };

  static void TerminateEntry(Entry& entry);
  static void JoinEntry(Entry& entry);

  mutable std::mutex mu_;
  uint64_t next_id_ = 1;
  std::unordered_map<std::string, std::shared_ptr<Entry>> procs_;
};

void RegisterBgProcessTools(ToolRegistry& registry, BgProcessManager* mgr);

}  // namespace orgness::llm
