#pragma once

#include "llm/tools.hpp"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace orgness::llm::detail {

inline constexpr size_t kBinaryProbeBytes = 8192;

[[nodiscard]] bool ResolveWorkspacePath(const std::filesystem::path& workspace_dir,
                                        std::string_view raw_path,
                                        bool must_exist,
                                        std::filesystem::path& out_abs,
                                        std::string& out_rel,
                                        std::string& out_err);

[[nodiscard]] bool LooksBinary(std::string_view data) noexcept;
[[nodiscard]] bool IsCancelled(const ToolContext& ctx) noexcept;
[[nodiscard]] ToolOutput FileError(std::string msg, std::string summary);
[[nodiscard]] std::string TruncateWithEllipsis(std::string_view s,
                                               size_t max_bytes);

void RegisterSearchTools(ToolRegistry& registry);
void RegisterShellTools(ToolRegistry& registry);

}  // namespace orgness::llm::detail
