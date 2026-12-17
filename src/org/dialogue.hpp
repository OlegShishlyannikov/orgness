#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace orgness::org {

struct OrgDocument;
struct OrgNode;

// Dialogue threading, DAG merge parents, heading link resolution, and
// linear thread-path extraction (migrated from the retired TreeState class).
std::vector<std::string> GetMergeParents(const OrgNode& node);
bool IsDialogueNode(const OrgNode& node);
bool StartsNewThread(const OrgNode& node);
bool HasDialogueChild(const OrgDocument& doc, std::string_view parent_id);
bool HasFollowingDialogueSibling(const OrgDocument& doc, std::string_view id);
std::string ContextParentId(const OrgDocument& doc, std::string_view id);
std::vector<std::string> BuildThreadPath(const OrgDocument& doc,
                                         std::string_view node_id);
std::string FindHeadingByLinkTarget(const OrgDocument& doc,
                                    std::string_view heading_query);

}  // namespace orgness::org
