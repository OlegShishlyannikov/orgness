#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "org/document.hpp"

namespace orgness::org::detail {

std::atomic<uint64_t>& GlobalIdSeq() noexcept;

std::string SanitizeSingleLine(std::string_view sv);
std::string FormatHeadlineLine(const OrgNode& node);
std::string FormatNewNodeRaw(
    const OrgNode& node,
    const std::vector<std::pair<std::string, std::string>>& props,
    std::string_view body);

void RebuildRawSourceWithOverrides(
    OrgDocument& doc,
    const std::unordered_map<std::string, std::string>& overrides);

void ApplyPropertyUpdates(
    OrgNode& node,
    const std::vector<std::pair<std::string, std::string>>& updates);

std::string RebuildNodeHeaderWithProperties(const OrgNode& node,
                                            std::string_view existing_slice);

std::string FormatManagedNodeFull(const OrgNode& node,
                                  std::string_view thinking,
                                  std::string_view body);

bool IsSyntheticId(std::string_view id) noexcept;

}  // namespace orgness::org::detail
