#include "org/schedule.hpp"

#include "util/text.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <limits>
#include <vector>

namespace orgness::org {

namespace {

constexpr int kMinYear = 1970;
constexpr int kMaxYear = 9999;
constexpr int kMaxRepeaterAmount = 100000;
constexpr std::array<const char*, 7> kWeekdays = {"Sun", "Mon", "Tue", "Wed",
                                                  "Thu", "Fri", "Sat"};

bool ParseFixedDigits(std::string_view sv, size_t count, int& out) {
  if (sv.size() != count) {
    return false;
  }
  int val = 0;
  for (char c : sv) {
    if (!util::IsAsciiDigit(c)) {
      return false;
    }
    val = val * 10 + (c - '0');
  }
  out = val;
  return true;
}

bool ParsePositiveInt(std::string_view sv, int max_val, int& out) {
  if (sv.empty()) {
    return false;
  }
  int64_t val = 0;
  for (char c : sv) {
    if (!util::IsAsciiDigit(c)) {
      return false;
    }
    val = val * 10 + (c - '0');
    if (val > max_val) {
      return false;
    }
  }
  if (val <= 0) {
    return false;
  }
  out = static_cast<int>(val);
  return true;
}

bool ParseUnitChar(char c, RepeaterUnit& out) {
  switch (c) {
    case 'm':
      out = RepeaterUnit::Minute;
      return true;
    case 'h':
      out = RepeaterUnit::Hour;
      return true;
    case 'd':
      out = RepeaterUnit::Day;
      return true;
    case 'w':
      out = RepeaterUnit::Week;
      return true;
    case 'M':
      out = RepeaterUnit::Month;
      return true;
    case 'y':
      out = RepeaterUnit::Year;
      return true;
    default:
      return false;
  }
}

char UnitChar(RepeaterUnit u) {
  switch (u) {
    case RepeaterUnit::Minute:
      return 'm';
    case RepeaterUnit::Hour:
      return 'h';
    case RepeaterUnit::Day:
      return 'd';
    case RepeaterUnit::Week:
      return 'w';
    case RepeaterUnit::Month:
      return 'M';
    case RepeaterUnit::Year:
      return 'y';
  }
  return 'd';
}

bool ParseRepeaterToken(std::string_view tok, OrgRepeater& out) {
  RepeaterKind kind = RepeaterKind::None;
  size_t pos = 0;
  if (tok.starts_with("++")) {
    kind = RepeaterKind::CatchUp;
    pos = 2;
  } else if (tok.starts_with(".+")) {
    kind = RepeaterKind::Restart;
    pos = 2;
  } else if (tok.starts_with("+")) {
    kind = RepeaterKind::Cumulative;
    pos = 1;
  } else {
    return false;
  }
  if (tok.size() <= pos + 1) {
    return false;
  }
  RepeaterUnit unit = RepeaterUnit::Day;
  if (!ParseUnitChar(tok.back(), unit)) {
    return false;
  }
  int amount = 0;
  if (!ParsePositiveInt(tok.substr(pos, tok.size() - pos - 1),
                        kMaxRepeaterAmount, amount)) {
    return false;
  }
  out = OrgRepeater{kind, amount, unit};
  return true;
}

bool IsWarningDelayToken(std::string_view tok) {
  size_t pos = 0;
  if (tok.starts_with("--")) {
    pos = 2;
  } else if (tok.starts_with("-")) {
    pos = 1;
  } else {
    return false;
  }
  if (tok.size() <= pos + 1) {
    return false;
  }
  RepeaterUnit unit = RepeaterUnit::Day;
  int amount = 0;
  return ParseUnitChar(tok.back(), unit) &&
         ParsePositiveInt(tok.substr(pos, tok.size() - pos - 1),
                          kMaxRepeaterAmount, amount);
}

bool ParseYmd(std::string_view tok, int& year, int& month, int& day) {
  if (tok.size() != 10 || tok[4] != '-' || tok[7] != '-') {
    return false;
  }
  return ParseFixedDigits(tok.substr(0, 4), 4, year) &&
         ParseFixedDigits(tok.substr(5, 2), 2, month) &&
         ParseFixedDigits(tok.substr(8, 2), 2, day) && year >= kMinYear &&
         year <= kMaxYear && month >= 1 && month <= 12 && day >= 1 && day <= 31;
}

bool ParseHm(std::string_view tok, int& hour, int& minute, bool allow_range) {
  std::string_view head = tok;
  if (allow_range) {
    const size_t dash = tok.find('-');
    if (dash != std::string_view::npos) {
      int end_h = 0;
      int end_m = 0;
      if (!ParseHm(tok.substr(dash + 1), end_h, end_m, false)) {
        return false;
      }
      head = tok.substr(0, dash);
    }
  }
  if (head.size() != 5 || head[2] != ':') {
    return false;
  }
  return ParseFixedDigits(head.substr(0, 2), 2, hour) &&
         ParseFixedDigits(head.substr(3, 2), 2, minute) && hour >= 0 &&
         hour <= 23 && minute >= 0 && minute <= 59;
}

bool IsLeapYear(int year) {
  return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

int DaysInMonth(int year, int month) {
  static constexpr std::array<int, 12> kDays = {31, 28, 31, 30, 31, 30,
                                                31, 31, 30, 31, 30, 31};
  if (month == 2 && IsLeapYear(year)) {
    return 29;
  }
  return kDays[static_cast<size_t>(std::clamp(month, 1, 12) - 1)];
}

std::optional<std::tm> ToLocalTm(std::chrono::system_clock::time_point tp) {
  const std::time_t tt = std::chrono::system_clock::to_time_t(tp);
  std::tm out{};
  if (::localtime_r(&tt, &out) == nullptr) {
    return std::nullopt;
  }
  return out;
}

std::chrono::system_clock::time_point FloorToMinute(
    std::chrono::system_clock::time_point tp) {
  const std::time_t tt = std::chrono::system_clock::to_time_t(tp);
  const std::time_t floored =
      tt - (tt >= 0 ? (tt % 60) : ((60 + (tt % 60)) % 60));
  return std::chrono::system_clock::from_time_t(floored);
}

std::optional<OrgTimestamp> BuildValidatedTimestamp(bool active,
                                                    int year,
                                                    int month,
                                                    int day,
                                                    int hour,
                                                    int minute,
                                                    bool has_time,
                                                    OrgRepeater repeater,
                                                    std::string_view raw_text) {
  if (year < kMinYear || year > kMaxYear || month < 1 || month > 12 ||
      day < 1 || day > DaysInMonth(year, month) || hour < 0 || hour > 23 ||
      minute < 0 || minute > 59) {
    return std::nullopt;
  }
  std::tm tm{};
  tm.tm_year = year - 1900;
  tm.tm_mon = month - 1;
  tm.tm_mday = day;
  tm.tm_hour = has_time ? hour : 0;
  tm.tm_min = has_time ? minute : 0;
  tm.tm_sec = 0;
  tm.tm_isdst = -1;
  const std::time_t tt = std::mktime(&tm);
  if (tt == static_cast<std::time_t>(-1)) {
    return std::nullopt;
  }
  std::tm check{};
  if (::localtime_r(&tt, &check) == nullptr) {
    return std::nullopt;
  }
  if (check.tm_year + 1900 != year || check.tm_mon + 1 != month ||
      check.tm_mday != day) {
    return std::nullopt;
  }
  OrgTimestamp ts;
  ts.active = active;
  ts.year = check.tm_year + 1900;
  ts.month = check.tm_mon + 1;
  ts.day = check.tm_mday;
  ts.hour = has_time ? check.tm_hour : 0;
  ts.minute = has_time ? check.tm_min : 0;
  ts.has_time = has_time;
  ts.repeater = repeater;
  ts.time_point = std::chrono::system_clock::from_time_t(tt);
  ts.raw = raw_text.empty() ? FormatOrgTimestamp(ts) : std::string(raw_text);
  return ts;
}

std::optional<OrgTimestamp> AddCalendarOffset(const OrgTimestamp& anchor,
                                              RepeaterUnit unit,
                                              int64_t total_units,
                                              bool active,
                                              bool has_time,
                                              OrgRepeater repeater) {
  if (total_units < 0) {
    return std::nullopt;
  }
  if (unit == RepeaterUnit::Month || unit == RepeaterUnit::Year) {
    const int64_t add_months =
        (unit == RepeaterUnit::Year) ? (total_units * 12) : total_units;
    const int64_t zero_month = static_cast<int64_t>(anchor.year) * 12 +
                               (anchor.month - 1) + add_months;
    const int64_t y64 = zero_month / 12;
    const int m = static_cast<int>(zero_month % 12) + 1;
    if (y64 < kMinYear || y64 > kMaxYear) {
      return std::nullopt;
    }
    const int y = static_cast<int>(y64);
    const int d = std::min(anchor.day, DaysInMonth(y, m));
    return BuildValidatedTimestamp(active, y, m, d, anchor.hour, anchor.minute,
                                   has_time, repeater, {});
  }
  if (unit == RepeaterUnit::Day || unit == RepeaterUnit::Week) {
    const int64_t add_days =
        (unit == RepeaterUnit::Week) ? (total_units * 7) : total_units;
    if (add_days > 4'000'000) {
      return std::nullopt;
    }
    std::tm tm{};
    tm.tm_year = anchor.year - 1900;
    tm.tm_mon = anchor.month - 1;
    tm.tm_mday = anchor.day + static_cast<int>(add_days);
    tm.tm_hour = has_time ? anchor.hour : 0;
    tm.tm_min = has_time ? anchor.minute : 0;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    const std::time_t tt = std::mktime(&tm);
    if (tt == static_cast<std::time_t>(-1)) {
      return std::nullopt;
    }
    const auto check = ToLocalTm(std::chrono::system_clock::from_time_t(tt));
    if (!check || check->tm_year + 1900 > kMaxYear) {
      return std::nullopt;
    }
    OrgTimestamp ts;
    ts.active = active;
    ts.year = check->tm_year + 1900;
    ts.month = check->tm_mon + 1;
    ts.day = check->tm_mday;
    ts.hour = has_time ? check->tm_hour : 0;
    ts.minute = has_time ? check->tm_min : 0;
    ts.has_time = has_time;
    ts.repeater = repeater;
    ts.time_point = std::chrono::system_clock::from_time_t(tt);
    ts.raw = FormatOrgTimestamp(ts);
    return ts;
  }
  const int64_t step_sec = (unit == RepeaterUnit::Hour) ? 3600 : 60;
  if (total_units > std::numeric_limits<int64_t>::max() / step_sec) {
    return std::nullopt;
  }
  const auto target_tp =
      anchor.time_point + std::chrono::seconds(total_units * step_sec);
  return MakeLocalTimestamp(target_tp, active, /*has_time=*/true, repeater);
}

std::vector<std::string_view> SplitWs(std::string_view text) {
  std::vector<std::string_view> out;
  size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() && util::IsAsciiSpace(text[i])) {
      ++i;
    }
    if (i >= text.size()) {
      break;
    }
    const size_t start = i;
    while (i < text.size() && !util::IsAsciiSpace(text[i])) {
      ++i;
    }
    out.push_back(text.substr(start, i - start));
  }
  return out;
}

bool IsLikelyWeekdayToken(std::string_view tok) {
  if (tok.empty()) {
    return false;
  }
  const unsigned char first = static_cast<unsigned char>(tok.front());
  if (util::IsAsciiDigit(static_cast<char>(first)) || first == '+' ||
      first == '-' || first == '.') {
    return false;
  }
  return tok.find(':') == std::string_view::npos;
}

std::optional<OrgTimestamp> ParseDateTokens(
    const std::vector<std::string_view>& toks,
    bool active,
    bool allow_range_and_warning,
    std::string_view raw_text) {
  if (toks.empty()) {
    return std::nullopt;
  }
  int year = 0;
  int month = 0;
  int day = 0;
  if (!ParseYmd(toks[0], year, month, day)) {
    return std::nullopt;
  }
  size_t idx = 1;
  if (idx < toks.size() && IsLikelyWeekdayToken(toks[idx])) {
    ++idx;
  }
  bool has_time = false;
  int hour = 0;
  int minute = 0;
  if (idx < toks.size() &&
      ParseHm(toks[idx], hour, minute, allow_range_and_warning)) {
    has_time = true;
    ++idx;
  }
  OrgRepeater repeater;
  bool saw_warning = false;
  for (; idx < toks.size(); ++idx) {
    OrgRepeater parsed_rep;
    if (!repeater.Valid() && ParseRepeaterToken(toks[idx], parsed_rep)) {
      repeater = parsed_rep;
    } else if (allow_range_and_warning && !saw_warning &&
               IsWarningDelayToken(toks[idx])) {
      saw_warning = true;
    } else {
      return std::nullopt;
    }
  }
  return BuildValidatedTimestamp(active, year, month, day, hour, minute,
                                 has_time, repeater, raw_text);
}

}  // namespace

std::optional<OrgTimestamp> ParseOrgTimestamp(std::string_view text) {
  const std::string_view t = util::TrimAllWs(text);
  if (t.size() < 12) {
    return std::nullopt;
  }
  const bool active = (t.front() == '<' && t.back() == '>');
  const bool inactive = (t.front() == '[' && t.back() == ']');
  if (!active && !inactive) {
    return std::nullopt;
  }
  const std::string_view inner = t.substr(1, t.size() - 2);
  if (inner.find_first_of("<>[]") != std::string_view::npos) {
    return std::nullopt;
  }
  return ParseDateTokens(SplitWs(inner), active,
                         /*allow_range_and_warning=*/true, t);
}

std::string FormatOrgTimestamp(const OrgTimestamp& ts) {
  std::tm tm{};
  tm.tm_year = ts.year - 1900;
  tm.tm_mon = ts.month - 1;
  tm.tm_mday = ts.day;
  tm.tm_hour = ts.has_time ? ts.hour : 0;
  tm.tm_min = ts.has_time ? ts.minute : 0;
  tm.tm_sec = 0;
  tm.tm_isdst = -1;
  std::time_t tt = std::mktime(&tm);
  int wday = 0;
  if (tt != static_cast<std::time_t>(-1)) {
    std::tm check{};
    if (::localtime_r(&tt, &check) != nullptr && check.tm_wday >= 0 &&
        check.tm_wday < 7) {
      wday = check.tm_wday;
    }
  }
  char buf[64];
  if (ts.has_time) {
    std::snprintf(buf, sizeof(buf), "%c%04d-%02d-%02d %s %02d:%02d",
                  ts.active ? '<' : '[', ts.year, ts.month, ts.day,
                  kWeekdays[static_cast<size_t>(wday)], ts.hour, ts.minute);
  } else {
    std::snprintf(buf, sizeof(buf), "%c%04d-%02d-%02d %s",
                  ts.active ? '<' : '[', ts.year, ts.month, ts.day,
                  kWeekdays[static_cast<size_t>(wday)]);
  }
  std::string out(buf);
  if (ts.repeater.Valid()) {
    out.push_back(' ');
    switch (ts.repeater.kind) {
      case RepeaterKind::Cumulative:
        out.push_back('+');
        break;
      case RepeaterKind::CatchUp:
        out += "++";
        break;
      case RepeaterKind::Restart:
        out += ".+";
        break;
      case RepeaterKind::None:
        break;
    }
    out += std::to_string(ts.repeater.amount);
    out.push_back(UnitChar(ts.repeater.unit));
  }
  out.push_back(ts.active ? '>' : ']');
  return out;
}

OrgTimestamp MakeLocalTimestamp(std::chrono::system_clock::time_point tp,
                                bool active,
                                bool has_time,
                                OrgRepeater repeater) {
  const auto floored = FloorToMinute(tp);
  const auto tm_opt = ToLocalTm(floored);
  OrgTimestamp ts;
  ts.active = active;
  ts.has_time = has_time;
  ts.repeater = repeater;
  if (tm_opt) {
    ts.year = tm_opt->tm_year + 1900;
    ts.month = tm_opt->tm_mon + 1;
    ts.day = tm_opt->tm_mday;
    ts.hour = has_time ? tm_opt->tm_hour : 0;
    ts.minute = has_time ? tm_opt->tm_min : 0;
  }
  if (!has_time && tm_opt) {
    std::tm mid = *tm_opt;
    mid.tm_hour = 0;
    mid.tm_min = 0;
    mid.tm_sec = 0;
    mid.tm_isdst = -1;
    const std::time_t tt = std::mktime(&mid);
    ts.time_point = (tt != static_cast<std::time_t>(-1))
                        ? std::chrono::system_clock::from_time_t(tt)
                        : floored;
  } else {
    ts.time_point = floored;
  }
  ts.raw = FormatOrgTimestamp(ts);
  return ts;
}

std::optional<OrgTimestamp> ParseUserScheduleInput(
    std::string_view input,
    std::chrono::system_clock::time_point now) {
  std::string_view t = util::TrimAllWs(input);
  if (t.empty()) {
    return std::nullopt;
  }
  if ((t.front() == '<' && t.back() == '>') ||
      (t.front() == '[' && t.back() == ']')) {
    t = util::TrimAllWs(t.substr(1, t.size() - 2));
  }
  if (t.find_first_of("<>[]") != std::string_view::npos) {
    return std::nullopt;
  }
  const auto toks = SplitWs(t);
  if (toks.empty()) {
    return std::nullopt;
  }

  // Relative offset: "+15m [+1h]" or "in 15m [+1h]".
  const bool has_in_kw = util::EqualsIgnoreCaseAscii(toks[0], "in");
  if (has_in_kw || toks[0].starts_with('+')) {
    const size_t dur_idx = has_in_kw ? 1 : 0;
    if (dur_idx >= toks.size() || toks.size() > dur_idx + 2) {
      return std::nullopt;
    }
    std::string_view dur = toks[dur_idx];
    if (dur.starts_with('+')) {
      dur.remove_prefix(1);
    }
    if (dur.size() < 2) {
      return std::nullopt;
    }
    RepeaterUnit unit = RepeaterUnit::Minute;
    int amount = 0;
    if (!ParseUnitChar(dur.back(), unit) ||
        !ParsePositiveInt(dur.substr(0, dur.size() - 1), kMaxRepeaterAmount,
                          amount)) {
      return std::nullopt;
    }
    OrgRepeater rep;
    if (dur_idx + 1 < toks.size() &&
        !ParseRepeaterToken(toks[dur_idx + 1], rep)) {
      return std::nullopt;
    }
    const OrgTimestamp base = MakeLocalTimestamp(
        FloorToMinute(now), /*active=*/true, /*has_time=*/true);
    return AddCalendarOffset(base, unit, amount, /*active=*/true,
                             /*has_time=*/true, rep);
  }

  // Time-only: "HH:MM [repeater]" (today if strictly after now, else tomorrow).
  int hour = 0;
  int minute = 0;
  if (ParseHm(toks[0], hour, minute, /*allow_range=*/false)) {
    if (toks.size() > 2) {
      return std::nullopt;
    }
    OrgRepeater rep;
    if (toks.size() == 2 && !ParseRepeaterToken(toks[1], rep)) {
      return std::nullopt;
    }
    const auto local_now = ToLocalTm(now);
    if (!local_now) {
      return std::nullopt;
    }
    auto cand = BuildValidatedTimestamp(
        /*active=*/true, local_now->tm_year + 1900, local_now->tm_mon + 1,
        local_now->tm_mday, hour, minute, /*has_time=*/true, rep, {});
    if (!cand) {
      return std::nullopt;
    }
    if (cand->time_point <= now) {
      return AddCalendarOffset(*cand, RepeaterUnit::Day, 1, /*active=*/true,
                               /*has_time=*/true, rep);
    }
    return cand;
  }

  // Absolute date: "YYYY-MM-DD [Day] [HH:MM] [repeater]".
  auto parsed = ParseDateTokens(toks, /*active=*/true,
                                /*allow_range_and_warning=*/false, {});
  if (parsed) {
    parsed->raw = FormatOrgTimestamp(*parsed);
  }
  return parsed;
}

std::optional<OrgTimestamp> AdvanceTimestampPast(
    const OrgTimestamp& ts,
    std::chrono::system_clock::time_point now) {
  if (!ts.repeater.Valid()) {
    return std::nullopt;
  }
  const RepeaterUnit unit = ts.repeater.unit;
  const int64_t amount = ts.repeater.amount;
  const bool next_has_time =
      ts.has_time || unit == RepeaterUnit::Minute || unit == RepeaterUnit::Hour;

  if (ts.repeater.kind == RepeaterKind::Restart) {
    const OrgTimestamp base = MakeLocalTimestamp(
        FloorToMinute(now), ts.active, next_has_time, ts.repeater);
    for (int64_t k = 1; k <= 16; ++k) {
      auto cand = AddCalendarOffset(base, unit, k * amount, ts.active,
                                    next_has_time, ts.repeater);
      if (!cand) {
        return std::nullopt;
      }
      if (cand->time_point > now) {
        return cand;
      }
    }
    return std::nullopt;
  }

  int64_t k = 1;
  if (ts.time_point <= now) {
    const int64_t diff_sec =
        std::chrono::duration_cast<std::chrono::seconds>(now - ts.time_point)
            .count();
    if (unit == RepeaterUnit::Minute) {
      k = std::max<int64_t>(1, diff_sec / (amount * 60));
    } else if (unit == RepeaterUnit::Hour) {
      k = std::max<int64_t>(1, diff_sec / (amount * 3600));
    } else if (unit == RepeaterUnit::Day) {
      k = std::max<int64_t>(1, diff_sec / (amount * 86400) - 1);
    } else if (unit == RepeaterUnit::Week) {
      k = std::max<int64_t>(1, diff_sec / (amount * 604800) - 1);
    } else if (const auto lnow = ToLocalTm(now)) {
      const int64_t months =
          static_cast<int64_t>((lnow->tm_year + 1900) - ts.year) * 12 +
          ((lnow->tm_mon + 1) - ts.month);
      const int64_t step_m =
          (unit == RepeaterUnit::Year) ? (amount * 12) : amount;
      k = std::max<int64_t>(1, months / step_m - 1);
    }
  }
  for (int iter = 0; iter < 64; ++iter, ++k) {
    if (k > std::numeric_limits<int64_t>::max() / amount) {
      return std::nullopt;
    }
    auto cand = AddCalendarOffset(ts, unit, k * amount, ts.active,
                                  next_has_time, ts.repeater);
    if (!cand) {
      return std::nullopt;
    }
    if (cand->time_point > now) {
      return cand;
    }
  }
  return std::nullopt;
}

std::string FormatRelativeDuration(std::chrono::seconds delta) {
  const bool overdue = delta.count() < 0;
  int64_t secs = overdue ? -delta.count() : delta.count();
  std::string mag;
  if (secs < 60) {
    mag = std::to_string(std::max<int64_t>(0, secs)) + "s";
  } else if (secs < 3600) {
    mag = std::to_string(secs / 60) + "m";
  } else if (secs < 86400) {
    const int64_t h = secs / 3600;
    const int64_t m = (secs % 3600) / 60;
    mag = std::to_string(h) + "h";
    if (m > 0) {
      mag += " " + std::to_string(m) + "m";
    }
  } else {
    const int64_t d = secs / 86400;
    const int64_t h = (secs % 86400) / 3600;
    mag = std::to_string(d) + "d";
    if (h > 0 && d < 7) {
      mag += " " + std::to_string(h) + "h";
    }
  }
  return overdue ? ("overdue " + mag) : ("in " + mag);
}

}  // namespace orgness::org
