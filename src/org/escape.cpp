#include "org/escape.hpp"

#include "org/document.hpp"
#include "org/schedule.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

namespace orgness::org {

namespace {

bool IsDrawerStartLine(std::string_view trimmed) noexcept {
  if (trimmed.size() < 3 || trimmed.front() != ':' || trimmed.back() != ':') {
    return false;
  }
  const std::string_view inner = trimmed.substr(1, trimmed.size() - 2);
  if (util::EqualsIgnoreCaseAscii(inner, "END")) {
    return false;
  }
  for (char c : inner) {
    const unsigned char uc = static_cast<unsigned char>(c);
    const bool ascii_alnum = (uc >= 'a' && uc <= 'z') ||
                             (uc >= 'A' && uc <= 'Z') ||
                             (uc >= '0' && uc <= '9');
    if (!ascii_alnum && c != '_' && c != '-') {
      return false;
    }
  }
  return true;
}

bool IsDrawerEndLine(std::string_view trimmed) noexcept {
  return util::EqualsIgnoreCaseAscii(trimmed, ":END:");
}

void UpdateOrgContainerState(std::string_view trimmed,
                             std::string& open_block_kind,
                             bool& in_drawer) {
  // Match ParseOrg container transitions: drawers ignore #+begin_/#+end_ and
  // close on :END:, while blocks ignore drawers and close only on exact
  // #+end_<kind> with no trailing tokens.
  if (in_drawer) {
    if (IsDrawerEndLine(trimmed)) {
      in_drawer = false;
    }
    return;
  }
  static constexpr std::string_view kBegin = "#+begin_";
  static constexpr std::string_view kEnd = "#+end_";
  if (open_block_kind.empty()) {
    if (trimmed.size() > kBegin.size() &&
        util::StartsWithIgnoreCaseAscii(trimmed, kBegin)) {
      size_t k_end = kBegin.size();
      while (k_end < trimmed.size() &&
             !util::IsAsciiHorizSpace(trimmed[k_end])) {
        ++k_end;
      }
      open_block_kind = util::ToUpperAscii(
          trimmed.substr(kBegin.size(), k_end - kBegin.size()));
    } else if (IsDrawerStartLine(trimmed)) {
      in_drawer = true;
    }
    return;
  }
  if (trimmed.size() >= kEnd.size() + open_block_kind.size() &&
      util::StartsWithIgnoreCaseAscii(trimmed, kEnd) &&
      util::EqualsIgnoreCaseAscii(
          trimmed.substr(kEnd.size(), open_block_kind.size()),
          open_block_kind)) {
    const size_t after = kEnd.size() + open_block_kind.size();
    if (util::TrimRightWs(trimmed.substr(after)).empty()) {
      open_block_kind.clear();
    }
  }
}

size_t LeadingHeadingStars(std::string_view line) noexcept {
  size_t stars = 0;
  while (stars < line.size() && line[stars] == '*') {
    ++stars;
  }
  if (stars > 0 && stars < line.size() && line[stars] == ' ') {
    return stars;
  }
  return 0;
}

bool IsManagedRoleHeading(std::string_view line, size_t stars) noexcept {
  const std::string_view rest = util::TrimLeftWs(line.substr(stars));
  size_t e = 0;
  while (e < rest.size() && !util::IsAsciiHorizSpace(rest[e])) {
    ++e;
  }
  const std::string_view tok = rest.substr(0, e);
  // Matches parser.cpp MatchKeyword (case-sensitive for managed Org role keywords,
  // including SUMMARY so an assistant body cannot inject a SUMMARY checkpoint).
  return tok == "USER" || tok == "ASSISTANT" || tok == "SYSTEM" ||
         tok == "MERGE" || tok == "STEP" || tok == "TOOL" || tok == "SUMMARY";
}

}  // namespace

size_t NodeHeaderEndOffset(std::string_view slice) {
  const size_t first_nl = slice.find('\n');
  if (first_nl == std::string_view::npos) {
    return slice.size();
  }
  size_t base_end = first_nl;
  size_t pos = first_nl + 1;
  if (const auto leading = FindLeadingPlanningLine(slice)) {
    base_end = leading->line_end_excl_nl;
    if (leading->line_end_incl_nl >= slice.size()) {
      return base_end;
    }
    pos = leading->line_end_incl_nl;
  }
  size_t nl = slice.find('\n', pos);
  const std::string_view line2 = util::TrimAllWs(
      nl == std::string_view::npos ? slice.substr(pos)
                                   : slice.substr(pos, nl - pos));
  if (!util::EqualsIgnoreCaseAscii(line2, ":PROPERTIES:") ||
      nl == std::string_view::npos) {
    return base_end;
  }
  pos = nl + 1;
  while (pos <= slice.size()) {
    nl = slice.find('\n', pos);
    const size_t line_end =
        (nl == std::string_view::npos) ? slice.size() : nl;
    if (util::EqualsIgnoreCaseAscii(
            util::TrimAllWs(slice.substr(pos, line_end - pos)), ":END:")) {
      return line_end;
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return base_end;
}

std::string EscapeOrgBlockLines(std::string_view content,
                                bool escape_drawer_end) {
  std::string out;
  out.reserve(content.size() + 32);
  size_t pos = 0;
  bool first = true;
  while (pos <= content.size()) {
    const size_t nl = content.find('\n', pos);
    const bool eof = (nl == std::string_view::npos);
    std::string_view line =
        eof ? content.substr(pos) : content.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (!first) {
      out.push_back('\n');
    }
    first = false;

    size_t indent = 0;
    while (indent < line.size() && util::IsAsciiHorizSpace(line[indent])) {
      ++indent;
    }
    const std::string_view rest = line.substr(indent);

    // Count leading commas so ",*", ",,*", ",#+", ",,#+" (and ",:END:" in
    // drawer mode) all get prefixed by one extra comma and round-trip
    // losslessly through UnescapeOrgLine.
    size_t commas = 0;
    while (commas < rest.size() && rest[commas] == ',') {
      ++commas;
    }
    const std::string_view after_commas = rest.substr(commas);
    bool needs_comma = false;
    if (util::StartsWithIgnoreCaseAscii(after_commas, "#+")) {
      needs_comma = true;
    } else if (escape_drawer_end &&
               util::EqualsIgnoreCaseAscii(util::TrimRightWs(after_commas),
                                           ":END:")) {
      needs_comma = true;
    } else if (!after_commas.empty() && after_commas.front() == '*') {
      if (commas > 0) {
        needs_comma = true;
      } else {
        size_t stars = 0;
        while (stars < after_commas.size() && after_commas[stars] == '*') {
          ++stars;
        }
        if (stars == after_commas.size() || after_commas[stars] == ' ') {
          needs_comma = true;
        }
      }
    }

    if (needs_comma) {
      out.append(line.substr(0, indent));
      out.push_back(',');
      out.append(rest);
    } else {
      out.append(line);
    }
    if (eof) {
      break;
    }
    pos = nl + 1;
  }
  return out;
}

std::string EscapeOrgExampleBody(std::string_view content) {
  return EscapeOrgBlockLines(content, /*escape_drawer_end=*/false);
}

std::string EscapeOrgThinkingBody(std::string_view raw) {
  return EscapeOrgBlockLines(raw, /*escape_drawer_end=*/true);
}

std::string EscapeOrgBodyHeadings(std::string_view raw_body,
                                  int max_escape_level) {
  std::string out;
  out.reserve(raw_body.size() + 8);
  std::string open_block_kind;
  bool in_drawer = false;
  size_t pos = 0;
  while (pos <= raw_body.size()) {
    const size_t nl = raw_body.find('\n', pos);
    std::string_view line = (nl == std::string_view::npos)
                                ? raw_body.substr(pos)
                                : raw_body.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    size_t indent = 0;
    while (indent < line.size() && util::IsAsciiHorizSpace(line[indent])) {
      ++indent;
    }
    const std::string_view trimmed = util::TrimRightWs(line.substr(indent));
    // Matches ParseOrg: an unescaped Org heading also closes an open drawer
    // (properties/thinking/extra), so check heading escape when outside blocks.
    size_t stars = 0;
    if (open_block_kind.empty() && indent == 0) {
      while (stars < line.size() && line[stars] == '*') {
        ++stars;
      }
    }
    const bool is_unescaped_heading =
        (stars > 0 && stars < line.size() && line[stars] == ' ');
    if (is_unescaped_heading && in_drawer) {
      in_drawer = false;
    }
    if (!is_unescaped_heading) {
      UpdateOrgContainerState(trimmed, open_block_kind, in_drawer);
    }

    if (is_unescaped_heading && static_cast<int>(stars) <= max_escape_level) {
      out.push_back(',');
      out.append(line);
    } else {
      out.append(line);
    }
    if (nl == std::string_view::npos) {
      break;
    }
    out.push_back('\n');
    pos = nl + 1;
  }
  return out;
}

std::string NestOrgBodyHeadings(std::string_view raw_body, int parent_level) {
  const int target_min_level = std::max(1, parent_level) + 1;

  // Normalize LLM-emitted headings in a single pass with a monotone level
  // stack so skipped jumps (e.g. "*" followed by "****") collapse cleanly to
  // contiguous levels without empty indent gaps, while preserving sibling
  // alignment and escaping managed role headings.
  std::vector<std::pair<size_t, int>> level_stack;
  std::string out;
  out.reserve(raw_body.size() + 16);
  std::string open_block_kind;
  bool in_drawer = false;
  size_t pos = 0;
  while (pos <= raw_body.size()) {
    const size_t nl = raw_body.find('\n', pos);
    std::string_view line = (nl == std::string_view::npos)
                                ? raw_body.substr(pos)
                                : raw_body.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    size_t indent = 0;
    while (indent < line.size() && util::IsAsciiHorizSpace(line[indent])) {
      ++indent;
    }
    const std::string_view trimmed = util::TrimRightWs(line.substr(indent));
    const size_t stars =
        (open_block_kind.empty() && indent == 0) ? LeadingHeadingStars(line) : 0;
    if (stars > 0 && in_drawer) {
      in_drawer = false;
    }
    if (stars == 0) {
      UpdateOrgContainerState(trimmed, open_block_kind, in_drawer);
    }
    if (open_block_kind.empty() && indent == 0 && stars > 0) {
      if (IsManagedRoleHeading(line, stars)) {
        out.push_back(',');
        out.append(line);
      } else {
        while (!level_stack.empty() && level_stack.back().first >= stars) {
          level_stack.pop_back();
        }
        const int out_level = level_stack.empty()
                                  ? target_min_level
                                  : (level_stack.back().second + 1);
        level_stack.emplace_back(stars, out_level);
        out.append(static_cast<size_t>(out_level), '*');
        out.append(line.substr(stars));
      }
    } else {
      out.append(line);
    }
    if (nl == std::string_view::npos) {
      break;
    }
    out.push_back('\n');
    pos = nl + 1;
  }
  return out;
}

}  // namespace orgness::org
