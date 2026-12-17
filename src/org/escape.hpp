#pragma once

#include <limits>
#include <string>
#include <string_view>

namespace orgness::org {

size_t NodeHeaderEndOffset(std::string_view node_raw_slice);

// Org-mode block body escaping (handles *, #+, and existing leading comma runs
// like ",*", ",,*", ",#+", ",,#+" for lossless round-trip with UnescapeOrgLine).
std::string EscapeOrgExampleBody(std::string_view content);

// Escapes :THINKING: drawer lines: ignores #+begin_ block state, comma-escapes
// all Org headings (any star count), :END: drawer closers (case-insensitive),
// and existing leading comma runs before *, #+, or :END: for lossless
// round-trip with UnescapeOrgLine(..., /*block_mode=*/true, /*drawer_mode=*/true).
std::string EscapeOrgThinkingBody(std::string_view raw);

// Escapes headings at or above `max_escape_level` outside #+begin_..#+end_ blocks.
std::string EscapeOrgBodyHeadings(
    std::string_view raw_body,
    int max_escape_level = std::numeric_limits<int>::max());

// Shifts headings in assistant replies below `parent_level` while escaping
// managed role keywords (USER/ASSISTANT/SYSTEM/MERGE/STEP/TOOL/SUMMARY).
std::string NestOrgBodyHeadings(std::string_view raw_body, int parent_level);

}  // namespace orgness::org
