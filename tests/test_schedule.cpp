#include <catch2/catch_test_macros.hpp>

#include "test_temp_dir.hpp"

#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "llm/config.hpp"
#include "llm/context.hpp"
#include "llm/runner.hpp"
#include "org/document.hpp"
#include "org/parser.hpp"
#include "org/schedule.hpp"

using namespace orgness::org;
using namespace orgness::llm;

namespace {

std::chrono::system_clock::time_point LocalTp(int y,
                                              int m,
                                              int d,
                                              int hh = 0,
                                              int mm = 0,
                                              int ss = 0) {
  std::tm tm{};
  tm.tm_year = y - 1900;
  tm.tm_mon = m - 1;
  tm.tm_mday = d;
  tm.tm_hour = hh;
  tm.tm_min = mm;
  tm.tm_sec = ss;
  tm.tm_isdst = -1;
  return std::chrono::system_clock::from_time_t(std::mktime(&tm));
}

class ScriptedToolProvider final : public LlmProvider {
 public:
  ScriptedToolProvider(std::string file_name,
                       std::shared_ptr<std::string> last_reply)
      : file_name_(std::move(file_name)), last_reply_(std::move(last_reply)) {}

  TurnResult StreamTurn(
      const ResolvedConfig&,
      std::string_view,
      std::string_view,
      const std::vector<Message>& messages,
      const std::vector<ToolSpec>&,
      const std::function<bool()>&,
      const std::function<void(const StreamEvent&)>&) override {
    TurnResult res;
    const int n = call_.fetch_add(1);
    if (n == 0) {
      res.stop_reason = StopReason::ToolUse;
      res.tool_calls.push_back(ToolCall{
          "call_w1", "write_file",
          "{\"path\":\"" + file_name_ + "\",\"content\":\"ok\"}"});
      return res;
    }
    for (const auto& m : messages) {
      if (m.role == Role::Tool && last_reply_) {
        *last_reply_ = m.text;
      }
    }
    res.stop_reason = StopReason::EndTurn;
    res.text = "finished";
    return res;
  }

 private:
  std::string file_name_;
  std::shared_ptr<std::string> last_reply_;
  std::atomic<int> call_{0};
};

}  // namespace

TEST_CASE("ParseOrgTimestamp parses active, inactive, date-only, repeaters, and rejects invalid dates",
          "[org][schedule]") {
  const auto full = ParseOrgTimestamp("<2026-12-11 Fri 09:30 +1d>");
  REQUIRE(full.has_value());
  CHECK(full->active);
  CHECK(full->year == 2026);
  CHECK(full->month == 12);
  CHECK(full->day == 11);
  CHECK(full->has_time);
  CHECK(full->hour == 9);
  CHECK(full->minute == 30);
  CHECK(full->repeater.kind == RepeaterKind::Cumulative);
  CHECK(full->repeater.amount == 1);
  CHECK(full->repeater.unit == RepeaterUnit::Day);
  CHECK(FormatOrgTimestamp(*full) == "<2026-12-11 Fri 09:30 +1d>");

  const auto inactive = ParseOrgTimestamp("[2026-12-11 08:15 .+2h]");
  REQUIRE(inactive.has_value());
  CHECK_FALSE(inactive->active);
  CHECK(inactive->repeater.kind == RepeaterKind::Restart);
  CHECK(inactive->repeater.amount == 2);
  CHECK(inactive->repeater.unit == RepeaterUnit::Hour);

  const auto catchup = ParseOrgTimestamp("<2026-12-12 Sat ++15m>");
  REQUIRE(catchup.has_value());
  CHECK(catchup->repeater.kind == RepeaterKind::CatchUp);
  CHECK(catchup->repeater.amount == 15);
  CHECK(catchup->repeater.unit == RepeaterUnit::Minute);

  const auto date_only = ParseOrgTimestamp("<2026-12-15 Tue>");
  REQUIRE(date_only.has_value());
  CHECK_FALSE(date_only->has_time);
  CHECK(date_only->hour == 0);
  CHECK(date_only->minute == 0);
  CHECK(FormatOrgTimestamp(*date_only) == "<2026-12-15 Tue>");

  const auto deadline_warn = ParseOrgTimestamp("<2026-12-20 Sun +1w -2d>");
  REQUIRE(deadline_warn.has_value());
  CHECK(deadline_warn->repeater.unit == RepeaterUnit::Week);

  const auto range = ParseOrgTimestamp("<2026-12-11 Fri 10:00-11:30>");
  REQUIRE(range.has_value());
  CHECK(range->hour == 10);
  CHECK(range->minute == 0);

  CHECK_FALSE(ParseOrgTimestamp("<2026-02-30 Mon 10:00>").has_value());
  CHECK_FALSE(ParseOrgTimestamp("<2026-12-11 Fri 25:00>").has_value());
  CHECK_FALSE(ParseOrgTimestamp("<2026-12-11 Fri 10:00 +0d>").has_value());
  CHECK_FALSE(ParseOrgTimestamp("<2026-12-11 Fri 10:00 +1x>").has_value());
  CHECK_FALSE(ParseOrgTimestamp("2026-12-11 Fri 10:00").has_value());
  CHECK_FALSE(ParseOrgTimestamp("<2026-12-11 Fri 10:00]").has_value());
}

TEST_CASE("ParseUserScheduleInput supports absolute, time-only, and relative inputs",
          "[org][schedule]") {
  const auto now = LocalTp(2026, 12, 11, 10, 15, 20);

  const auto abs = ParseUserScheduleInput("2026-12-15 09:00 +1d", now);
  REQUIRE(abs.has_value());
  CHECK(FormatOrgTimestamp(*abs) == "<2026-12-15 Tue 09:00 +1d>");

  const auto day_only = ParseUserScheduleInput("2026-12-20", now);
  REQUIRE(day_only.has_value());
  CHECK_FALSE(day_only->has_time);
  CHECK(FormatOrgTimestamp(*day_only) == "<2026-12-20 Sun>");

  const auto later_today = ParseUserScheduleInput("14:30", now);
  REQUIRE(later_today.has_value());
  CHECK(later_today->day == 11);
  CHECK(later_today->hour == 14);
  CHECK(later_today->minute == 30);

  const auto past_today = ParseUserScheduleInput("09:00 ++1d", now);
  REQUIRE(past_today.has_value());
  CHECK(past_today->day == 12);
  CHECK(past_today->hour == 9);
  CHECK(past_today->repeater.kind == RepeaterKind::CatchUp);

  const auto rel = ParseUserScheduleInput("+15m", now);
  REQUIRE(rel.has_value());
  CHECK(rel->hour == 10);
  CHECK(rel->minute == 30);
  CHECK_FALSE(rel->repeater.Valid());

  const auto rel_rep = ParseUserScheduleInput("in 10m +1h", now);
  REQUIRE(rel_rep.has_value());
  CHECK(rel_rep->hour == 10);
  CHECK(rel_rep->minute == 25);
  CHECK(rel_rep->repeater.kind == RepeaterKind::Cumulative);
  CHECK(rel_rep->repeater.unit == RepeaterUnit::Hour);

  CHECK_FALSE(ParseUserScheduleInput("", now).has_value());
  CHECK_FALSE(ParseUserScheduleInput("not-a-date", now).has_value());
  CHECK_FALSE(ParseUserScheduleInput("+0m", now).has_value());
}

TEST_CASE("AdvanceTimestampPast handles catch-up, restart, and end-of-month clamping",
          "[org][schedule]") {
  const auto daily = ParseOrgTimestamp("<2026-12-01 Tue 09:00 ++1d>");
  REQUIRE(daily.has_value());
  const auto next_daily =
      AdvanceTimestampPast(*daily, LocalTp(2026, 12, 11, 10, 0, 0));
  REQUIRE(next_daily.has_value());
  CHECK(FormatOrgTimestamp(*next_daily) == "<2026-12-12 Sat 09:00 ++1d>");

  const auto restart = ParseOrgTimestamp("<2026-12-01 Tue 09:00 .+2h>");
  REQUIRE(restart.has_value());
  const auto next_restart =
      AdvanceTimestampPast(*restart, LocalTp(2026, 12, 11, 10, 22, 45));
  REQUIRE(next_restart.has_value());
  CHECK(next_restart->day == 11);
  CHECK(next_restart->hour == 12);
  CHECK(next_restart->minute == 22);

  const auto jan31 = ParseOrgTimestamp("<2026-01-31 Sat 08:00 +1M>");
  REQUIRE(jan31.has_value());
  const auto feb = AdvanceTimestampPast(*jan31, LocalTp(2026, 2, 1, 0, 0, 0));
  REQUIRE(feb.has_value());
  CHECK(feb->year == 2026);
  CHECK(feb->month == 2);
  CHECK(feb->day == 28);
  const auto mar = AdvanceTimestampPast(*jan31, LocalTp(2026, 3, 1, 0, 0, 0));
  REQUIRE(mar.has_value());
  CHECK(mar->month == 3);
  CHECK(mar->day == 31);
}

TEST_CASE("Canonical planning lines survive property updates, body edits, trigger transitions, and context stripping",
          "[org][schedule][llm]") {
  OrgDocument doc = ParseOrg(
      "* USER TODO Morning check\n"
      "SCHEDULED: <2026-12-11 Fri 09:00> DEADLINE: <2026-12-12 Sat>\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "Check system status\n"
      "\n"
      "* USER TODO Repeating report\n"
      ":PROPERTIES:\n"
      ":ID: u2\n"
      ":END:\n"
      "SCHEDULED: <2026-12-11 Fri 08:00 +1d>\n"
      "Generate daily summary\n"
      "\n"
      "* USER DONE Finished task\n"
      "SCHEDULED: <2026-12-11 Fri 07:00>\n"
      ":PROPERTIES:\n"
      ":ID: u3\n"
      ":END:\n"
      "Already done\n");

  const auto now = LocalTp(2026, 12, 11, 9, 5, 0);
  const auto due = CollectDueScheduledNodeIds(doc, now);
  REQUIRE(due == std::vector<std::string>{"u1", "u2"});

  // UpsertNodeProperties must keep a single :PROPERTIES: drawer below the planning line.
  REQUIRE(UpsertNodeProperties(doc, "u1", {{"CUSTOM", "1"}}));
  const std::string u1_slice(doc.NodeRawSlice(*doc.Find("u1")));
  const size_t first_props = u1_slice.find(":PROPERTIES:");
  REQUIRE(first_props != std::string::npos);
  CHECK(u1_slice.find(":PROPERTIES:", first_props + 1) == std::string::npos);
  CHECK(u1_slice.find("SCHEDULED:") < first_props);

  // SetNodeRawBody keeps leading planning line intact.
  REQUIRE(SetNodeRawBody(doc, "u1", "Check disk usage"));
  CHECK(doc.NodeRawSlice(*doc.Find("u1")).find("SCHEDULED: <2026-12-11 Fri 09:00>") !=
        std::string_view::npos);

  // BuildContext strips leading planning lines from prompt text.
  const auto ctx = BuildContext(doc, "u1", {}, {}, false, false);
  REQUIRE(ctx.messages.size() == 1);
  CHECK(ctx.messages[0].text.find("SCHEDULED:") == std::string::npos);
  CHECK(ctx.messages[0].text.find("Check disk usage") != std::string::npos);

  // One-shot trigger deactivates SCHEDULED, writes CLOSED & LAST_RUN, preserves DEADLINE, flips TODO -> DONE.
  bool rep1 = true;
  REQUIRE(MarkScheduledNodeTriggered(doc, "u1", now, rep1));
  CHECK_FALSE(rep1);
  const NodePlanning p1 = ExtractNodePlanning(doc, *doc.Find("u1"));
  REQUIRE(p1.scheduled.has_value());
  CHECK_FALSE(p1.scheduled->active);
  REQUIRE(p1.closed.has_value());
  CHECK(FormatOrgTimestamp(*p1.closed) == "[2026-12-11 Fri 09:05]");
  REQUIRE(p1.deadline.has_value());
  CHECK(p1.deadline->active);
  CHECK(GetProperty(*doc.Find("u1"), "LAST_RUN") == "[2026-12-11 Fri 09:05]");
  CHECK(doc.Find("u1")->title == "DONE Morning check");

  // Repeating trigger updates after-properties line in place, advances past now, keeps TODO.
  bool rep2 = false;
  REQUIRE(MarkScheduledNodeTriggered(doc, "u2", now, rep2));
  CHECK(rep2);
  SchedulePlacement place2 = SchedulePlacement::None;
  const NodePlanning p2 = ExtractNodePlanning(doc, *doc.Find("u2"), &place2);
  CHECK(place2 == SchedulePlacement::AfterProperties);
  REQUIRE(p2.scheduled.has_value());
  CHECK(p2.scheduled->active);
  CHECK(FormatOrgTimestamp(*p2.scheduled) == "<2026-12-12 Sat 08:00 +1d>");
  CHECK_FALSE(p2.closed.has_value());
  CHECK(GetProperty(*doc.Find("u2"), "LAST_RUN") == "[2026-12-11 Fri 09:05]");
  CHECK(doc.Find("u2")->title == "TODO Repeating report");

  // SetNodeScheduled inserts before :PROPERTIES: when none exists, and clears cleanly.
  const std::string u4 = AddChildNode(doc, "", NodeKind::User, "Fresh", "Body");
  const auto ts = ParseOrgTimestamp("<2026-12-15 Tue 12:00>");
  REQUIRE(SetNodeScheduled(doc, u4, ts));
  SchedulePlacement place4 = SchedulePlacement::None;
  CHECK(ExtractNodePlanning(doc, *doc.Find(u4), &place4).scheduled.has_value());
  CHECK(place4 == SchedulePlacement::BeforeProperties);
  REQUIRE(SetNodeScheduled(doc, u4, std::nullopt));
  CHECK_FALSE(ExtractNodePlanning(doc, *doc.Find(u4)).scheduled.has_value());
}

TEST_CASE("SkipOverdueSchedules skips overdue USER/MERGE nodes without CLOSED or LAST_RUN",
          "[org][schedule]") {
  OrgDocument doc = ParseOrg(
      "* USER TODO Old once\n"
      "SCHEDULED: <2026-12-10 Thu 10:00>\n"
      ":PROPERTIES:\n:ID: u1\n:END:\n"
      "Hi\n"
      "* USER Old repeat\n"
      "SCHEDULED: <2026-12-09 Wed 08:00 +1d>\n"
      ":PROPERTIES:\n:ID: u2\n:END:\n"
      "Ping\n"
      "* Raw note\n"
      "SCHEDULED: <2026-12-08 Tue 08:00>\n"
      "Leave untouched\n");

  const size_t skipped = SkipOverdueSchedules(doc, LocalTp(2026, 12, 11, 9, 0));
  CHECK(skipped == 2);
  const auto p1 = ExtractNodePlanning(doc, *doc.Find("u1"));
  REQUIRE(p1.scheduled.has_value());
  CHECK_FALSE(p1.scheduled->active);
  CHECK_FALSE(p1.closed.has_value());
  CHECK_FALSE(GetProperty(*doc.Find("u1"), "LAST_RUN").has_value());
  CHECK(doc.Find("u1")->title == "TODO Old once");

  const auto p2 = ExtractNodePlanning(doc, *doc.Find("u2"));
  REQUIRE(p2.scheduled.has_value());
  CHECK(p2.scheduled->active);
  CHECK(FormatOrgTimestamp(*p2.scheduled) == "<2026-12-12 Sat 08:00 +1d>");
  CHECK_FALSE(GetProperty(*doc.Find("u2"), "LAST_RUN").has_value());

  // Non-USER/MERGE Raw heading stays active.
  const std::string raw_id = doc.root_ids[2];
  CHECK(ExtractNodePlanning(doc, *doc.Find(raw_id)).scheduled->active);
}

TEST_CASE("SCHEDULE_TOOLS config parses, inherits, validates, and governs RunManager without blocking modal",
          "[llm][schedule]") {
  const OrgDocument doc = ParseOrg(
      "#+PROVIDER: openai\n"
      "#+MODEL: gpt-test\n"
      "#+READ_API_KEY_COMMAND: none\n"
      "#+SCHEDULE_TOOLS: readonly\n"
      "* USER Root\n"
      ":PROPERTIES:\n:ID: r1\n:END:\n"
      "Hi\n"
      "** USER Auto\n"
      ":PROPERTIES:\n:ID: r2\n:SCHEDULE_TOOLS: AUTO\n:END:\n"
      "Go\n"
      "** USER Invalid\n"
      ":PROPERTIES:\n:ID: r3\n:SCHEDULE_TOOLS: yolo\n:END:\n"
      "No\n");

  const auto r1 = ResolveConfig(doc, "r1");
  REQUIRE(r1.Ok());
  CHECK(r1.config.schedule_tools == ToolApprovalMode::Readonly);
  const auto r2 = ResolveConfig(doc, "r2");
  REQUIRE(r2.Ok());
  CHECK(r2.config.schedule_tools == ToolApprovalMode::Auto);
  CHECK_FALSE(ResolveConfig(doc, "r3").Ok());

  namespace fs = std::filesystem;
  orgness::test::ScopedTempDir tmp_ws("sched_tools");
  const fs::path& ws = tmp_ws.path;

  auto run_mode = [&](ToolApprovalMode mode, const std::string& fname,
                      std::string& tool_reply) {
    auto captured = std::make_shared<std::string>();
    RunManager mgr(nullptr, [&](WireProtocol) {
      return std::make_unique<ScriptedToolProvider>(fname, captured);
    });
    RunRequest req;
    req.assistant_node_id = "a1";
    req.target_node_id = "r1";
    req.config = r1.config;
    req.context.messages = {{Role::User, "write", {}, {}, {}, {}, false}};
    req.doc_snapshot = std::make_shared<OrgDocument>(doc);
    req.workspace_dir = ws;
    req.generate_title = false;
    req.require_tool_approval = true;
    req.tool_approval_mode = mode;
    REQUIRE(mgr.StartRun(std::move(req)));
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(4);
    bool done = false;
    while (std::chrono::steady_clock::now() < deadline && !done) {
      CHECK_FALSE(mgr.PendingApproval().has_value());
      for (const auto& u : mgr.DrainUpdates()) {
        if (u.final_state.has_value()) {
          done = true;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(done);
    tool_reply = *captured;
  };

  std::string ro_reply;
  run_mode(ToolApprovalMode::Readonly, "denied.txt", ro_reply);
  CHECK(ro_reply.find("SCHEDULE_TOOLS=readonly") != std::string::npos);
  CHECK_FALSE(fs::exists(ws / "denied.txt"));

  std::string auto_reply;
  run_mode(ToolApprovalMode::Auto, "allowed.txt", auto_reply);
  CHECK(fs::exists(ws / "allowed.txt"));
}

TEST_CASE("SetNodeDeadline preserves SCHEDULED and CycleNodeTodoKeyword respects #+TODO",
          "[schedule][phase2]") {
  OrgDocument doc = ParseOrg(
      "#+TODO: TODO(t) NEXT(n) | DONE(d)\n\n"
      "* USER Ship release\n"
      "SCHEDULED: <2026-12-11 Fri 10:00>\n"
      ":PROPERTIES:\n"
      ":ID: n1\n"
      ":END:\n"
      "details\n");

  const auto dl = ParseOrgTimestamp("<2026-12-15 Tue 18:00>");
  REQUIRE(dl.has_value());
  REQUIRE(SetNodeDeadline(doc, "n1", dl));
  const auto plan1 = ExtractNodePlanning(doc, *doc.Find("n1"));
  REQUIRE(plan1.scheduled.has_value());
  REQUIRE(plan1.deadline.has_value());
  CHECK(plan1.scheduled->day == 11);
  CHECK(plan1.deadline->day == 15);
  CHECK(plan1.deadline->hour == 18);

  REQUIRE(SetNodeDeadline(doc, "n1", std::nullopt));
  const auto plan2 = ExtractNodePlanning(doc, *doc.Find("n1"));
  REQUIRE(plan2.scheduled.has_value());
  CHECK_FALSE(plan2.deadline.has_value());

  std::string kw;
  REQUIRE(CycleNodeTodoKeyword(doc, "n1", &kw));
  CHECK(kw == "TODO");
  CHECK(doc.Find("n1")->title == "TODO Ship release");
  REQUIRE(CycleNodeTodoKeyword(doc, "n1", &kw));
  CHECK(kw == "NEXT");
  CHECK(doc.Find("n1")->title == "NEXT Ship release");
  REQUIRE(CycleNodeTodoKeyword(doc, "n1", &kw));
  CHECK(kw == "DONE");
  CHECK(doc.Find("n1")->title == "DONE Ship release");
  REQUIRE(CycleNodeTodoKeyword(doc, "n1", &kw));
  CHECK(kw.empty());
  CHECK(doc.Find("n1")->title == "Ship release");
}
