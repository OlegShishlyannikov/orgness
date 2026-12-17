#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <string_view>
#include <unistd.h>

namespace orgness::test {

// Process- and thread-unique RAII temporary directory safe under parallel ctest -j.
struct ScopedTempDir {
  std::filesystem::path path;

  explicit ScopedTempDir(std::string_view tag = "tmp") {
    static std::atomic<uint64_t> seq{1};
    const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed);
    path = std::filesystem::temp_directory_path() /
           ("orgness_test_" + std::string(tag) + "_" +
            std::to_string(::getpid()) + "_" + std::to_string(n));
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }

  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;
};

}  // namespace orgness::test
