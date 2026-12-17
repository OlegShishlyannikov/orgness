#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "org/document.hpp"

namespace orgness::org {

enum class RepeaterKind {
  None,
  Cumulative,  // +
  CatchUp,     // ++
  Restart,     // .+
};

enum class RepeaterUnit {
  Minute,  // m
  Hour,    // h
  Day,     // d
  Week,    // w
  Month,   // M
  Year,    // y
};

struct OrgRepeater {
  RepeaterKind kind = RepeaterKind::None;
  int amount = 0;
  RepeaterUnit unit = RepeaterUnit::Day;

  bool Valid() const { return kind != RepeaterKind::None && amount > 0; }
};

struct OrgTimestamp {
  bool active = true;
  int year = 1970;
  int month = 1;
  int day = 1;
  int hour = 0;
  int minute = 0;
  bool has_time = false;
  OrgRepeater repeater;
  std::string raw;
  std::chrono::system_clock::time_point time_point{};
};

struct NodePlanning {
  std::optional<OrgTimestamp> scheduled;
  std::optional<OrgTimestamp> deadline;
  std::optional<OrgTimestamp> closed;
};

enum class SchedulePlacement {
  None,
  BeforeProperties,
  AfterProperties,
};

struct PlanningLineSpan {
  size_t line_start = 0;
  size_t line_end_excl_nl = 0;
  size_t line_end_incl_nl = 0;
  SchedulePlacement placement = SchedulePlacement::None;
};

bool IsPlanningLineText(std::string_view line);

std::optional<PlanningLineSpan> FindLeadingPlanningLine(
    std::string_view node_raw_slice);

std::optional<PlanningLineSpan> FindNodePlanningLine(
    std::string_view node_raw_slice);

std::optional<OrgTimestamp> ParseOrgTimestamp(std::string_view text);

std::string FormatOrgTimestamp(const OrgTimestamp& ts);

OrgTimestamp MakeLocalTimestamp(std::chrono::system_clock::time_point tp,
                                bool active,
                                bool has_time = true,
                                OrgRepeater repeater = {});

std::optional<OrgTimestamp> ParseUserScheduleInput(
    std::string_view input,
    std::chrono::system_clock::time_point now);

std::optional<OrgTimestamp> AdvanceTimestampPast(
    const OrgTimestamp& ts,
    std::chrono::system_clock::time_point now);

NodePlanning ParsePlanningLine(std::string_view line);

NodePlanning ExtractNodePlanning(const OrgDocument& doc,
                                 const OrgNode& node,
                                 SchedulePlacement* placement_out = nullptr);

// Pass nullptr to keep a field unchanged, optional(nullopt) to remove it, or
// optional(formatted_timestamp) to insert/replace its value.
std::string RewritePlanningLine(
    std::string_view existing_line,
    const std::optional<std::string>* new_scheduled,
    const std::optional<std::string>* new_closed,
    const std::optional<std::string>* new_deadline = nullptr);

bool IsNodeClosedHeading(const OrgNode& node);
bool IsNodeClosedHeading(const OrgDocument& doc, const OrgNode& node);

bool IsNodeScheduleEligible(const OrgDocument& doc, const OrgNode& node);

std::vector<std::string> CollectDueScheduledNodeIds(
    const OrgDocument& doc,
    std::chrono::system_clock::time_point now);

std::optional<std::chrono::system_clock::time_point> NextScheduledWakeup(
    const OrgDocument& doc,
    std::chrono::system_clock::time_point now);

std::string FormatRelativeDuration(std::chrono::seconds delta);

bool SetNodeScheduled(OrgDocument& doc,
                      std::string_view id,
                      const std::optional<OrgTimestamp>& scheduled);

bool SetNodeDeadline(OrgDocument& doc,
                     std::string_view id,
                     const std::optional<OrgTimestamp>& deadline);

bool MarkScheduledNodeTriggered(OrgDocument& doc,
                                std::string_view id,
                                std::chrono::system_clock::time_point now,
                                bool& out_was_repeating);

size_t SkipOverdueSchedules(OrgDocument& doc,
                            std::chrono::system_clock::time_point now,
                            std::vector<std::string>* log_lines = nullptr);

}  // namespace orgness::org
