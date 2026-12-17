#include "org/schedule.hpp"

#include "org/internal.hpp"
#include "org/parser.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <cstddef>
#include <ranges>
#include <vector>

namespace orgness::org {

namespace {

struct PlanningFieldMatch {
  enum class Kind { Scheduled, Deadline, Closed };
  Kind kind;
  size_t start = 0;
  size_t end = 0;
  std::string_view raw_ts;
};

std::vector<PlanningFieldMatch> ScanPlanningFields(std::string_view line) {
  std::vector<PlanningFieldMatch> out;
  size_t i = 0;
  while (i < line.size()) {
    if (line[i] == '<' || line[i] == '[') {
      const char close = (line[i] == '<') ? '>' : ']';
      const size_t end = line.find(close, i + 1);
      if (end == std::string_view::npos) {
        break;
      }
      i = end + 1;
      continue;
    }
    const bool at_boundary =
        (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t');
    if (at_boundary) {
      const std::string_view tail = line.substr(i);
      PlanningFieldMatch::Kind kind = PlanningFieldMatch::Kind::Scheduled;
      size_t kw_len = 0;
      if (util::StartsWithIgnoreCaseAscii(tail, "SCHEDULED:")) {
        kind = PlanningFieldMatch::Kind::Scheduled;
        kw_len = 10;
      } else if (util::StartsWithIgnoreCaseAscii(tail, "DEADLINE:")) {
        kind = PlanningFieldMatch::Kind::Deadline;
        kw_len = 9;
      } else if (util::StartsWithIgnoreCaseAscii(tail, "CLOSED:")) {
        kind = PlanningFieldMatch::Kind::Closed;
        kw_len = 7;
      }
      if (kw_len > 0) {
        size_t ts_start = i + kw_len;
        while (ts_start < line.size() &&
               (line[ts_start] == ' ' || line[ts_start] == '\t')) {
          ++ts_start;
        }
        if (ts_start < line.size() &&
            (line[ts_start] == '<' || line[ts_start] == '[')) {
          const char close = (line[ts_start] == '<') ? '>' : ']';
          const size_t ts_end = line.find(close, ts_start + 1);
          if (ts_end != std::string_view::npos) {
            out.push_back({kind, i, ts_end + 1,
                           line.substr(ts_start, ts_end + 1 - ts_start)});
            i = ts_end + 1;
            continue;
          }
        }
      }
    }
    ++i;
  }
  return out;
}

bool ApplyNodePlanningUpdate(
    OrgDocument& doc,
    std::string_view id,
    const std::optional<std::string>* new_scheduled,
    const std::optional<std::string>* new_closed,
    const std::optional<std::string>* new_deadline = nullptr) {
  OrgNode* node = doc.Find(id);
  if (!node) {
    return false;
  }
  const std::string node_id = node->id;
  const std::string_view slice = doc.NodeRawSlice(*node);
  std::string updated;
  if (const auto span = FindNodePlanningLine(slice)) {
    const std::string_view existing_line = slice.substr(
        span->line_start, span->line_end_excl_nl - span->line_start);
    const std::string rewritten = RewritePlanningLine(
        existing_line, new_scheduled, new_closed, new_deadline);
    if (rewritten == existing_line) {
      return false;
    }
    if (rewritten.empty()) {
      size_t cut_start = span->line_start;
      size_t cut_end = span->line_end_incl_nl;
      if (cut_end >= slice.size() && cut_start > 0 &&
          slice[cut_start - 1] == '\n') {
        --cut_start;
      }
      updated.assign(slice.substr(0, cut_start));
      updated.append(slice.substr(cut_end));
    } else {
      updated.assign(slice.substr(0, span->line_start));
      updated.append(rewritten);
      updated.append(slice.substr(span->line_end_excl_nl));
    }
  } else {
    const std::string rewritten =
        RewritePlanningLine({}, new_scheduled, new_closed, new_deadline);
    if (rewritten.empty()) {
      return false;
    }
    const size_t first_nl = slice.find('\n');
    if (first_nl == std::string_view::npos) {
      updated.assign(slice);
      updated.push_back('\n');
      updated.append(rewritten);
    } else {
      updated.assign(slice.substr(0, first_nl + 1));
      updated.append(rewritten);
      updated.push_back('\n');
      updated.append(slice.substr(first_nl + 1));
    }
  }
  const OrgDocument reparsed = ParseOrg(updated);
  if (!reparsed.root_ids.empty()) {
    if (const OrgNode* rn = reparsed.Find(reparsed.root_ids.front())) {
      node->body = rn->body;
    }
  }
  detail::RebuildRawSourceWithOverrides(doc, {{node_id, std::move(updated)}});
  return true;
}

}  // namespace

bool IsPlanningLineText(std::string_view line) {
  const std::string_view t = util::TrimLeftWs(line);
  return util::StartsWithIgnoreCaseAscii(t, "SCHEDULED:") ||
         util::StartsWithIgnoreCaseAscii(t, "DEADLINE:") ||
         util::StartsWithIgnoreCaseAscii(t, "CLOSED:");
}

std::optional<PlanningLineSpan> FindLeadingPlanningLine(
    std::string_view slice) {
  const size_t first_nl = slice.find('\n');
  if (first_nl == std::string_view::npos || first_nl + 1 >= slice.size()) {
    return std::nullopt;
  }
  const size_t start = first_nl + 1;
  const size_t nl = slice.find('\n', start);
  const size_t end_raw = (nl == std::string_view::npos) ? slice.size() : nl;
  size_t end_excl = end_raw;
  if (end_excl > start && slice[end_excl - 1] == '\r') {
    --end_excl;
  }
  if (!IsPlanningLineText(slice.substr(start, end_excl - start))) {
    return std::nullopt;
  }
  const size_t end_incl =
      (nl == std::string_view::npos) ? slice.size() : (nl + 1);
  return PlanningLineSpan{start, end_excl, end_incl,
                          SchedulePlacement::BeforeProperties};
}

std::optional<PlanningLineSpan> FindNodePlanningLine(std::string_view slice) {
  if (auto leading = FindLeadingPlanningLine(slice)) {
    return leading;
  }
  const size_t hdr = NodeHeaderEndOffset(slice);
  if (hdr >= slice.size() || slice[hdr] != '\n' || hdr + 1 >= slice.size()) {
    return std::nullopt;
  }
  const size_t start = hdr + 1;
  const size_t nl = slice.find('\n', start);
  const size_t end_raw = (nl == std::string_view::npos) ? slice.size() : nl;
  size_t end_excl = end_raw;
  if (end_excl > start && slice[end_excl - 1] == '\r') {
    --end_excl;
  }
  if (!IsPlanningLineText(slice.substr(start, end_excl - start))) {
    return std::nullopt;
  }
  const size_t end_incl =
      (nl == std::string_view::npos) ? slice.size() : (nl + 1);
  return PlanningLineSpan{start, end_excl, end_incl,
                          SchedulePlacement::AfterProperties};
}

NodePlanning ParsePlanningLine(std::string_view line) {
  NodePlanning out;
  for (const auto& f : ScanPlanningFields(line)) {
    auto parsed = ParseOrgTimestamp(f.raw_ts);
    if (!parsed) {
      continue;
    }
    if (f.kind == PlanningFieldMatch::Kind::Scheduled && !out.scheduled) {
      out.scheduled = std::move(parsed);
    } else if (f.kind == PlanningFieldMatch::Kind::Deadline && !out.deadline) {
      out.deadline = std::move(parsed);
    } else if (f.kind == PlanningFieldMatch::Kind::Closed && !out.closed) {
      out.closed = std::move(parsed);
    }
  }
  return out;
}

NodePlanning ExtractNodePlanning(const OrgDocument& doc,
                                 const OrgNode& node,
                                 SchedulePlacement* placement_out) {
  if (placement_out) {
    *placement_out = SchedulePlacement::None;
  }
  const std::string_view slice = doc.NodeRawSlice(node);
  const auto span = FindNodePlanningLine(slice);
  if (!span) {
    return {};
  }
  if (placement_out) {
    *placement_out = span->placement;
  }
  return ParsePlanningLine(slice.substr(
      span->line_start, span->line_end_excl_nl - span->line_start));
}

std::string RewritePlanningLine(
    std::string_view existing_line,
    const std::optional<std::string>* new_scheduled,
    const std::optional<std::string>* new_closed,
    const std::optional<std::string>* new_deadline) {
  size_t indent_len = 0;
  while (indent_len < existing_line.size() &&
         (existing_line[indent_len] == ' ' ||
          existing_line[indent_len] == '\t')) {
    ++indent_len;
  }
  const std::string_view indent = existing_line.substr(0, indent_len);
  const std::string_view body = existing_line.substr(indent_len);
  const auto fields = ScanPlanningFields(body);

  bool replaced_sched = false;
  bool replaced_closed = false;
  bool replaced_deadline = false;
  std::vector<std::string> pieces;
  auto push_trimmed = [&](std::string_view chunk) {
    const std::string_view t = util::TrimAllWs(chunk);
    if (!t.empty()) {
      pieces.emplace_back(t);
    }
  };
  size_t cursor = 0;
  for (const auto& f : fields) {
    if (f.start > cursor) {
      push_trimmed(body.substr(cursor, f.start - cursor));
    }
    if (f.kind == PlanningFieldMatch::Kind::Scheduled &&
        new_scheduled != nullptr) {
      if (!replaced_sched && new_scheduled->has_value() &&
          !new_scheduled->value().empty()) {
        pieces.push_back("SCHEDULED: " + new_scheduled->value());
      }
      replaced_sched = true;
    } else if (f.kind == PlanningFieldMatch::Kind::Closed &&
               new_closed != nullptr) {
      if (!replaced_closed && new_closed->has_value() &&
          !new_closed->value().empty()) {
        pieces.push_back("CLOSED: " + new_closed->value());
      }
      replaced_closed = true;
    } else if (f.kind == PlanningFieldMatch::Kind::Deadline &&
               new_deadline != nullptr) {
      if (!replaced_deadline && new_deadline->has_value() &&
          !new_deadline->value().empty()) {
        pieces.push_back("DEADLINE: " + new_deadline->value());
      }
      replaced_deadline = true;
    } else {
      push_trimmed(body.substr(f.start, f.end - f.start));
    }
    cursor = f.end;
  }
  if (cursor < body.size()) {
    push_trimmed(body.substr(cursor));
  }

  if (new_scheduled != nullptr && !replaced_sched &&
      new_scheduled->has_value() && !new_scheduled->value().empty()) {
    size_t ins = 0;
    if (!pieces.empty() &&
        util::StartsWithIgnoreCaseAscii(pieces.front(), "CLOSED:")) {
      ins = 1;
    }
    pieces.insert(pieces.begin() + static_cast<ptrdiff_t>(ins),
                  "SCHEDULED: " + new_scheduled->value());
  }
  if (new_closed != nullptr && !replaced_closed && new_closed->has_value() &&
      !new_closed->value().empty()) {
    pieces.insert(pieces.begin(), "CLOSED: " + new_closed->value());
  }
  if (new_deadline != nullptr && !replaced_deadline &&
      new_deadline->has_value() && !new_deadline->value().empty()) {
    pieces.push_back("DEADLINE: " + new_deadline->value());
  }

  if (pieces.empty()) {
    return {};
  }
  std::string out(indent);
  for (size_t i = 0; i < pieces.size(); ++i) {
    if (i > 0) {
      out.push_back(' ');
    }
    out += pieces[i];
  }
  return out;
}

bool IsNodeClosedHeading(const OrgNode& node) {
  const std::string_view title = util::TrimAllWs(node.title);
  if (title.empty()) {
    return false;
  }
  size_t end = 0;
  while (end < title.size() && !util::IsAsciiSpace(title[end])) {
    ++end;
  }
  const std::string_view first = title.substr(0, end);
  return util::EqualsIgnoreCaseAscii(first, "DONE") ||
         util::EqualsIgnoreCaseAscii(first, "CANCELLED");
}

bool IsNodeClosedHeading(const OrgDocument& doc, const OrgNode& node) {
  if (IsNodeClosedHeading(node)) {
    return true;
  }
  const std::string_view title = util::TrimAllWs(node.title);
  if (title.empty()) {
    return false;
  }
  size_t end = 0;
  while (end < title.size() && !util::IsAsciiSpace(title[end])) {
    ++end;
  }
  const std::string_view first = title.substr(0, end);
  for (const auto& kw : ParseTodoConfig(doc).done) {
    if (util::EqualsIgnoreCaseAscii(first, kw)) {
      return true;
    }
  }
  return false;
}

bool IsNodeScheduleEligible(const OrgDocument& doc, const OrgNode& node) {
  if (node.kind != NodeKind::User && node.kind != NodeKind::Merge) {
    return false;
  }
  return !IsNodeClosedHeading(doc, node);
}

std::vector<std::string> CollectDueScheduledNodeIds(
    const OrgDocument& doc,
    std::chrono::system_clock::time_point now) {
  std::vector<std::string> due;
  TraversePreOrder(doc, [&](const OrgNode& node) {
    if (!IsNodeScheduleEligible(doc, node)) {
      return;
    }
    const NodePlanning plan = ExtractNodePlanning(doc, node);
    if (plan.scheduled && plan.scheduled->active &&
        plan.scheduled->time_point <= now) {
      due.push_back(node.id);
    }
  });
  return due;
}

std::optional<std::chrono::system_clock::time_point> NextScheduledWakeup(
    const OrgDocument& doc,
    std::chrono::system_clock::time_point now) {
  std::optional<std::chrono::system_clock::time_point> earliest;
  TraversePreOrder(doc, [&](const OrgNode& node) {
    if (!IsNodeScheduleEligible(doc, node)) {
      return;
    }
    const NodePlanning plan = ExtractNodePlanning(doc, node);
    if (!plan.scheduled || !plan.scheduled->active) {
      return;
    }
    const auto tp = std::max(plan.scheduled->time_point, now);
    if (!earliest || tp < *earliest) {
      earliest = tp;
    }
  });
  return earliest;
}

bool SetNodeScheduled(OrgDocument& doc,
                      std::string_view id,
                      const std::optional<OrgTimestamp>& scheduled) {
  std::optional<std::string> formatted;
  if (scheduled.has_value()) {
    formatted = FormatOrgTimestamp(*scheduled);
  }
  return ApplyNodePlanningUpdate(doc, id, &formatted, nullptr, nullptr);
}

bool SetNodeDeadline(OrgDocument& doc,
                     std::string_view id,
                     const std::optional<OrgTimestamp>& deadline) {
  std::optional<std::string> formatted;
  if (deadline.has_value()) {
    formatted = FormatOrgTimestamp(*deadline);
  }
  return ApplyNodePlanningUpdate(doc, id, nullptr, nullptr, &formatted);
}

bool CycleNodeTodoKeyword(OrgDocument& doc,
                          std::string_view id,
                          std::string* out_new_keyword) {
  const OrgNode* node = doc.Find(id);
  if (!node || IsNodeReadOnly(doc, node->id)) {
    return false;
  }
  const std::vector<std::string> seq = ParseTodoConfig(doc).sequence;

  const std::string_view title = util::TrimAllWs(node->title);
  size_t first_end = 0;
  while (first_end < title.size() &&
         !util::IsAsciiHorizSpace(title[first_end])) {
    ++first_end;
  }
  const std::string_view first_tok = title.substr(0, first_end);
  const std::string_view rest = util::TrimAllWs(title.substr(first_end));

  size_t match_idx = seq.size();
  for (size_t i = 0; i < seq.size(); ++i) {
    if (util::EqualsIgnoreCaseAscii(first_tok, seq[i])) {
      match_idx = i;
      break;
    }
  }

  std::string next_kw;
  std::string next_title;
  if (match_idx == seq.size()) {
    next_kw = seq.front();
    next_title = title.empty() ? next_kw : (next_kw + " " + std::string(title));
  } else if (match_idx + 1 < seq.size()) {
    next_kw = seq[match_idx + 1];
    next_title = rest.empty() ? next_kw : (next_kw + " " + std::string(rest));
  } else {
    next_kw.clear();
    next_title = std::string(rest);
  }
  if (out_new_keyword) {
    *out_new_keyword = next_kw;
  }
  return RenameNode(doc, id, next_title);
}

bool SetNodeTodoKeyword(OrgDocument& doc,
                        std::string_view id,
                        std::string_view keyword) {
  const OrgNode* node = doc.Find(id);
  if (!node || IsNodeReadOnly(doc, node->id)) {
    return false;
  }
  std::vector<std::string> seq = {"TODO", "DONE", "NEXT", "WAIT", "WAITING",
                                  "HOLD", "CANCELLED"};
  for (const auto& kw : ParseTodoConfig(doc).sequence) {
    if (std::ranges::find(seq, kw) == seq.end()) {
      seq.push_back(kw);
    }
  }
  const std::string_view title = util::TrimAllWs(node->title);
  size_t first_end = 0;
  while (first_end < title.size() &&
         !util::IsAsciiHorizSpace(title[first_end])) {
    ++first_end;
  }
  const std::string_view first_tok = title.substr(0, first_end);
  std::string_view base = title;
  for (const auto& kw : seq) {
    if (util::EqualsIgnoreCaseAscii(first_tok, kw)) {
      base = util::TrimAllWs(title.substr(first_end));
      break;
    }
  }
  const std::string_view clean_kw = util::TrimAllWs(keyword);
  std::string next_title;
  if (clean_kw.empty()) {
    next_title = std::string(base);
  } else {
    const std::string up_kw = util::ToUpperAscii(clean_kw);
    next_title = base.empty() ? up_kw : (up_kw + " " + std::string(base));
  }
  return RenameNode(doc, id, next_title);
}

bool MarkScheduledNodeTriggered(OrgDocument& doc,
                                std::string_view id,
                                std::chrono::system_clock::time_point now,
                                bool& out_was_repeating) {
  out_was_repeating = false;
  const OrgNode* node = doc.Find(id);
  if (!node) {
    return false;
  }
  const NodePlanning plan = ExtractNodePlanning(doc, *node);
  if (!plan.scheduled || !plan.scheduled->active) {
    return false;
  }
  const OrgTimestamp sched = *plan.scheduled;
  const std::string stamp = FormatOrgTimestamp(
      MakeLocalTimestamp(now, /*active=*/false, /*has_time=*/true));
  if (sched.repeater.Valid()) {
    out_was_repeating = true;
    std::optional<std::string> next_str;
    if (const auto next = AdvanceTimestampPast(sched, now)) {
      next_str = FormatOrgTimestamp(*next);
    } else {
      OrgTimestamp inactive = sched;
      inactive.active = false;
      next_str = FormatOrgTimestamp(inactive);
    }
    ApplyNodePlanningUpdate(doc, id, &next_str, nullptr);
    UpsertNodeProperties(doc, id, {{"LAST_RUN", stamp}});
    return true;
  }
  OrgTimestamp inactive = sched;
  inactive.active = false;
  const std::optional<std::string> inactive_str = FormatOrgTimestamp(inactive);
  const std::optional<std::string> closed_str = stamp;
  ApplyNodePlanningUpdate(doc, id, &inactive_str, &closed_str);
  UpsertNodeProperties(doc, id, {{"LAST_RUN", stamp}});
  if (const OrgNode* updated = doc.Find(id)) {
    const auto todo_cfg = ParseTodoConfig(doc);
    const std::string done_kw =
        todo_cfg.done.empty() ? std::string("DONE") : todo_cfg.done.front();
    const std::string_view cur_title = util::TrimAllWs(updated->title);
    size_t kw_end = 0;
    while (kw_end < cur_title.size() && !util::IsAsciiSpace(cur_title[kw_end])) {
      ++kw_end;
    }
    const std::string_view first = cur_title.substr(0, kw_end);
    const bool is_active_todo =
        util::EqualsIgnoreCaseAscii(first, "TODO") ||
        std::ranges::any_of(todo_cfg.active, [&](const std::string& kw) {
          return util::EqualsIgnoreCaseAscii(first, kw);
        });
    if (is_active_todo) {
      const std::string_view rest = util::TrimAllWs(cur_title.substr(kw_end));
      RenameNode(doc, id,
                 rest.empty() ? done_kw : (done_kw + " " + std::string(rest)));
    }
  }
  return true;
}

size_t SkipOverdueSchedules(OrgDocument& doc,
                            std::chrono::system_clock::time_point now,
                            std::vector<std::string>* log_lines) {
  std::vector<std::string> ids;
  TraversePreOrder(doc, [&](const OrgNode& n) {
    if (IsNodeScheduleEligible(doc, n)) {
      const NodePlanning plan = ExtractNodePlanning(doc, n);
      if (plan.scheduled && plan.scheduled->active &&
          plan.scheduled->time_point < now) {
        ids.push_back(n.id);
      }
    }
  });
  size_t count = 0;
  for (const auto& id : ids) {
    const OrgNode* n = doc.Find(id);
    if (!n) {
      continue;
    }
    const NodePlanning plan = ExtractNodePlanning(doc, *n);
    if (!plan.scheduled || !plan.scheduled->active ||
        plan.scheduled->time_point >= now) {
      continue;
    }
    const std::string old_raw = plan.scheduled->raw;
    std::optional<std::string> next_str;
    if (plan.scheduled->repeater.Valid()) {
      if (const auto next = AdvanceTimestampPast(*plan.scheduled, now)) {
        next_str = FormatOrgTimestamp(*next);
      }
    }
    if (!next_str.has_value()) {
      OrgTimestamp inactive = *plan.scheduled;
      inactive.active = false;
      next_str = FormatOrgTimestamp(inactive);
    }
    if (ApplyNodePlanningUpdate(doc, id, &next_str, nullptr)) {
      ++count;
      if (log_lines) {
        log_lines->push_back(id + ": " + old_raw + " -> " + *next_str);
      }
    }
  }
  return count;
}

}  // namespace orgness::org
