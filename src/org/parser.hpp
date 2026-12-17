#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "org/document.hpp"

namespace orgness::org {

struct ParseFileResult {
  std::optional<OrgDocument> document;
  std::string error;
};

std::string UnescapeOrgLine(std::string_view line,
                            bool block_mode,
                            bool drawer_mode = false);
OrgDocument ParseOrg(std::string_view content);
ParseFileResult ParseOrgFile(const std::filesystem::path& path);

}  // namespace orgness::org
