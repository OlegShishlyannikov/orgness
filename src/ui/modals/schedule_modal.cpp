#include "ui/modals/schedule_modal.hpp"

#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/component/mouse.hpp"
#include "ftxui-kitty/screen/box.hpp"
#include "ui/ftxui_factories.hpp"
#include "ui/platform_io.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <format>
#include <utility>
#include <vector>

namespace orgness::ui {

namespace {

int DaysInMonth(int y, int m) {
  static constexpr std::array<int, 12> kDays = {31, 28, 31, 30, 31, 30,
                                                31, 31, 30, 31, 30, 31};
  const bool leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
  if (m == 2 && leap) {
    return 29;
  }
  return kDays[static_cast<size_t>(std::clamp(m, 1, 12) - 1)];
}

class ScheduleModal final : public IModal {
 public:
  explicit ScheduleModal(ScheduleModalSpec spec) : spec_(std::move(spec)) {
    repeaters_ = {
        org::OrgRepeater{},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 15,
                         org::RepeaterUnit::Minute},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 30,
                         org::RepeaterUnit::Minute},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 1,
                         org::RepeaterUnit::Hour},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 1,
                         org::RepeaterUnit::Day},
        org::OrgRepeater{org::RepeaterKind::CatchUp, 1, org::RepeaterUnit::Day},
        org::OrgRepeater{org::RepeaterKind::Restart, 1, org::RepeaterUnit::Day},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 1,
                         org::RepeaterUnit::Week},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 1,
                         org::RepeaterUnit::Month},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 1,
                         org::RepeaterUnit::Year},
    };
    day_boxes_.fill(kEmptyBox);
    LoadField(0);
  }

  std::string_view Id() const noexcept override { return "schedule"; }
  ModalFlags Flags() const noexcept override {
    return ModalFlags::PausesMedia | ModalFlags::BlocksCaretBlink;
  }
  bool IsOpen() const noexcept override { return open_; }

  void Close() override {
    open_ = false;
    digit_buf_ = -1;
    box_ = kEmptyBox;
    cal_box_ = kEmptyBox;
    tab_sched_box_ = kEmptyBox;
    tab_dead_box_ = kEmptyBox;
    prev_month_box_ = kEmptyBox;
    next_month_box_ = kEmptyBox;
    hour_box_ = kEmptyBox;
    hour_up_box_ = kEmptyBox;
    hour_down_box_ = kEmptyBox;
    min_box_ = kEmptyBox;
    min_up_box_ = kEmptyBox;
    min_down_box_ = kEmptyBox;
    rep_box_ = kEmptyBox;
    rep_prev_box_ = kEmptyBox;
    rep_next_box_ = kEmptyBox;
    apply_box_ = kEmptyBox;
    clear_box_ = kEmptyBox;
    cancel_box_ = kEmptyBox;
    day_boxes_.fill(kEmptyBox);
  }

  ftxui::Element Render(ftxui::Element background,
                        int /*term_cols*/,
                        int /*term_rows*/) override {
    using namespace ftxui;
    const auto tr = [&](TextKey k) { return std::string(Tr(spec_.lang, k)); };
    const auto& month_names = MonthNames(spec_.lang);
    day_boxes_.fill(kEmptyBox);

    const auto now_tt =
        std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm today_tm{};
    const bool have_today = (::localtime_r(&now_tt, &today_tm) != nullptr);
    const int today_y = today_tm.tm_year + 1900;
    const int today_m = today_tm.tm_mon + 1;
    const int today_d = today_tm.tm_mday;

    std::tm first_tm{};
    first_tm.tm_year = year_ - 1900;
    first_tm.tm_mon = month_ - 1;
    first_tm.tm_mday = 1;
    first_tm.tm_hour = 12;
    first_tm.tm_isdst = -1;
    int lead_blanks = 0;
    const std::time_t first_tt = std::mktime(&first_tm);
    std::tm first_out{};
    if (first_tt != static_cast<std::time_t>(-1) &&
        ::localtime_r(&first_tt, &first_out)) {
      lead_blanks = (first_out.tm_wday + 6) % 7;
    }
    const int days_count = DaysInMonth(year_, month_);
    const std::string month_title =
        std::string(
            month_names[static_cast<size_t>(std::clamp(month_, 1, 12) - 1)]) +
        " " + std::to_string(year_);
    const bool cal_focused = (focus_ == Focus::Calendar);

    Elements cal_rows;
    cal_rows.push_back(hbox({
        text("‹") | dim | reflect(prev_month_box_),
        filler(),
        text(month_title) | bold |
            color(cal_focused ? Color::White : Color::GrayLight),
        filler(),
        text("›") | dim | reflect(next_month_box_),
    }));
    cal_rows.push_back(text(tr(TextKey::SchedWeekdays)) | dim);

    int day_num = 1;
    for (int week = 0; week < 6; ++week) {
      Elements cols;
      for (int wd = 0; wd < 7; ++wd) {
        if (wd > 0) cols.push_back(text(" "));
        const int cell = week * 7 + wd;
        if (cell < lead_blanks || day_num > days_count) {
          cols.push_back(text("  "));
          continue;
        }
        Element cell_el = text(std::format("{:2d}", day_num));
        const bool is_sel = (day_num == day_);
        const bool is_today = have_today && (year_ == today_y) &&
                              (month_ == today_m) && (day_num == today_d);
        if (is_sel && cal_focused) {
          cell_el = std::move(cell_el) | bold | inverted;
        } else if (is_sel) {
          cell_el =
              std::move(cell_el) | bold | color(Color::RGB(56, 189, 248));
        } else if (is_today) {
          cell_el = std::move(cell_el) | color(Color::CyanLight) | underlined;
        } else if (wd >= 5) {
          cell_el = std::move(cell_el) | dim;
        }
        cols.push_back(std::move(cell_el) |
                       reflect(day_boxes_[static_cast<size_t>(day_num)]));
        ++day_num;
      }
      cal_rows.push_back(hbox(std::move(cols)));
    }
    Element cal_col =
        vbox(std::move(cal_rows)) | size(WIDTH, EQUAL, 20) | reflect(cal_box_);

    Element hour_el = text(std::format(" {:02d} ", hour_)) | bold;
    Element min_el = text(std::format(" {:02d} ", minute_)) | bold;
    hour_el = (focus_ == Focus::Hour)
                  ? (std::move(hour_el) | inverted)
                  : (std::move(hour_el) | color(Color::RGB(56, 189, 248)));
    min_el = (focus_ == Focus::Minute)
                 ? (std::move(min_el) | inverted)
                 : (std::move(min_el) | color(Color::RGB(56, 189, 248)));

    std::string rep_label = tr(TextKey::SchedRepeatNone);
    bool has_repeater = false;
    if (rep_idx_ >= 0 && rep_idx_ < static_cast<int>(repeaters_.size()) &&
        repeaters_[static_cast<size_t>(rep_idx_)].Valid()) {
      rep_label =
          FormatRepeaterSuffix(repeaters_[static_cast<size_t>(rep_idx_)]);
      has_repeater = true;
    }
    Element rep_val = text(" " + rep_label + " ");
    if (focus_ == Focus::Repeat) {
      rep_val = std::move(rep_val) | bold | inverted;
    } else if (has_repeater) {
      rep_val = std::move(rep_val) | color(Color::RGB(192, 132, 252));
    }

    Element time_col =
        vbox({
            text(tr(TextKey::SchedTime)) | dim,
            text(""),
            hbox({
                text(" ▲  ") | dim | reflect(hour_up_box_),
                text(" "),
                text(" ▲  ") | dim | reflect(min_up_box_),
            }),
            hbox({
                std::move(hour_el) | reflect(hour_box_),
                text(":") | bold,
                std::move(min_el) | reflect(min_box_),
            }),
            hbox({
                text(" ▼  ") | dim | reflect(hour_down_box_),
                text(" "),
                text(" ▼  ") | dim | reflect(min_down_box_),
            }),
            text(""),
            text(tr(TextKey::SchedRepeat)) | dim,
            hbox({
                text("‹") | dim | reflect(rep_prev_box_),
                std::move(rep_val) | reflect(rep_box_),
                text("›") | dim | reflect(rep_next_box_),
            }),
        }) |
        size(WIDTH, GREATER_THAN, 13);

    Element apply_btn = text(" " + tr(TextKey::BtnApply) + " ") | bold;
    apply_btn = (focus_ == Focus::Apply)
                    ? (std::move(apply_btn) | inverted)
                    : (std::move(apply_btn) | color(Color::RGB(134, 239, 172)));
    Element cancel_btn = text(" " + tr(TextKey::BtnCancel) + " ");
    if (focus_ == Focus::Cancel) {
      cancel_btn = std::move(cancel_btn) | bold | inverted;
    }
    Elements btn_row = {
        text("  "),
        std::move(apply_btn) | reflect(apply_box_),
    };
    if (had_existing_) {
      Element clear_btn = text(" " + tr(TextKey::BtnClear) + " ");
      clear_btn =
          (focus_ == Focus::Clear)
              ? (std::move(clear_btn) | bold | inverted)
              : (std::move(clear_btn) | color(Color::RGB(248, 113, 113)));
      btn_row.push_back(text("  "));
      btn_row.push_back(std::move(clear_btn) | reflect(clear_box_));
    } else {
      clear_box_ = kEmptyBox;
    }
    btn_row.push_back(text("  "));
    btn_row.push_back(std::move(cancel_btn) | reflect(cancel_box_));
    btn_row.push_back(text("  "));

    const std::string preview = org::FormatOrgTimestamp(BuildTimestamp());
    Element sched_tab = text(" " + tr(TextKey::SchedTabScheduled) + " ");
    Element dead_tab = text(" " + tr(TextKey::SchedTabDeadline) + " ");
    if (kind_ == 0) {
      sched_tab =
          std::move(sched_tab) | bold | color(Color::CyanLight) | underlined;
      dead_tab = std::move(dead_tab) | dim;
    } else {
      sched_tab = std::move(sched_tab) | dim;
      dead_tab = std::move(dead_tab) | bold | color(Color::RGB(248, 113, 113)) |
                 underlined;
    }

    Element modal =
        vbox({
            text(""),
            hbox({
                text("  "),
                std::move(sched_tab) | reflect(tab_sched_box_),
                text("  "),
                std::move(dead_tab) | reflect(tab_dead_box_),
                text("  "),
            }),
            text("  " + preview + "  ") |
                color(kind_ == 1 ? Color::RGB(248, 113, 113) : Color::CyanLight),
            text(""),
            hbox({
                text("  "),
                std::move(cal_col),
                text("    "),
                std::move(time_col),
                text("  "),
            }),
            text(""),
            hbox(std::move(btn_row)),
            text(""),
        }) |
        bgcolor(Color::RGB(22, 24, 30)) | reflect(box_) | clear_under | center;
    return dbox({std::move(background), std::move(modal)});
  }

  bool OnEvent(ftxui::Event event) override {
    using namespace ftxui;
    if (event == Event::Custom) {
      return false;
    }
    std::vector<Focus> order = {Focus::Calendar, Focus::Hour, Focus::Minute,
                                Focus::Repeat, Focus::Apply};
    if (had_existing_) {
      order.push_back(Focus::Clear);
    }
    order.push_back(Focus::Cancel);

    auto step_focus = [&](int delta) {
      digit_buf_ = -1;
      const auto it = std::ranges::find(order, focus_);
      const int idx =
          (it == order.end()) ? 0 : static_cast<int>(it - order.begin());
      const int n = static_cast<int>(order.size());
      focus_ = order[static_cast<size_t>((idx + delta % n + n) % n)];
    };
    auto step_repeat = [&](int delta) {
      if (repeaters_.empty()) return;
      const int n = static_cast<int>(repeaters_.size());
      rep_idx_ = (rep_idx_ + delta % n + n) % n;
    };

    if (event.is_mouse()) {
      const auto& m = event.mouse();
      if (m.button == Mouse::WheelUp || m.button == Mouse::WheelDown) {
        const int dir = (m.button == Mouse::WheelUp) ? 1 : -1;
        digit_buf_ = -1;
        if (HitBox(hour_box_, m.x, m.y)) {
          hour_ = (hour_ + dir + 24) % 24;
        } else if (HitBox(min_box_, m.x, m.y)) {
          minute_ = (minute_ + dir + 60) % 60;
        } else if (HitBox(rep_box_, m.x, m.y)) {
          step_repeat(-dir);
        } else if (HitBox(cal_box_, m.x, m.y)) {
          ShiftMonths(-dir);
        }
        return true;
      }
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
        digit_buf_ = -1;
        if (HitBox(tab_sched_box_, m.x, m.y)) {
          if (kind_ != 0) LoadField(0);
        } else if (HitBox(tab_dead_box_, m.x, m.y)) {
          if (kind_ != 1) LoadField(1);
        } else if (HitBox(apply_box_, m.x, m.y)) {
          Commit(BuildTimestamp());
        } else if (had_existing_ && HitBox(clear_box_, m.x, m.y)) {
          Commit(std::nullopt);
        } else if (HitBox(cancel_box_, m.x, m.y) ||
                   (HasRenderedBox(box_) && !box_.Contain(m.x, m.y))) {
          Close();
        } else if (HitBox(prev_month_box_, m.x, m.y)) {
          focus_ = Focus::Calendar;
          ShiftMonths(-1);
        } else if (HitBox(next_month_box_, m.x, m.y)) {
          focus_ = Focus::Calendar;
          ShiftMonths(1);
        } else if (HitBox(hour_up_box_, m.x, m.y)) {
          focus_ = Focus::Hour;
          hour_ = (hour_ + 1) % 24;
        } else if (HitBox(hour_down_box_, m.x, m.y)) {
          focus_ = Focus::Hour;
          hour_ = (hour_ + 23) % 24;
        } else if (HitBox(hour_box_, m.x, m.y)) {
          focus_ = Focus::Hour;
        } else if (HitBox(min_up_box_, m.x, m.y)) {
          focus_ = Focus::Minute;
          minute_ = (minute_ + 1) % 60;
        } else if (HitBox(min_down_box_, m.x, m.y)) {
          focus_ = Focus::Minute;
          minute_ = (minute_ + 59) % 60;
        } else if (HitBox(min_box_, m.x, m.y)) {
          focus_ = Focus::Minute;
        } else if (HitBox(rep_prev_box_, m.x, m.y)) {
          focus_ = Focus::Repeat;
          step_repeat(-1);
        } else if (HitBox(rep_next_box_, m.x, m.y)) {
          focus_ = Focus::Repeat;
          step_repeat(1);
        } else if (HitBox(rep_box_, m.x, m.y)) {
          focus_ = Focus::Repeat;
          step_repeat(1);
        } else {
          for (int d = 1; d <= 31; ++d) {
            if (HitBox(day_boxes_[static_cast<size_t>(d)], m.x, m.y)) {
              focus_ = Focus::Calendar;
              day_ = d;
              break;
            }
          }
        }
      }
      return true;
    }

    if (event == Event::Escape || IsAltLetter(event, 's')) {
      Close();
      return true;
    }
    if (event == Event::Character('s') || event == Event::Character('S')) {
      if (kind_ != 0) LoadField(0);
      return true;
    }
    if (event == Event::Character('d') || event == Event::Character('D')) {
      if (kind_ != 1) LoadField(1);
      return true;
    }
    if (event == Event::Tab) {
      step_focus(1);
      return true;
    }
    if (event == Event::TabReverse) {
      step_focus(-1);
      return true;
    }
    if (event == Event::Return) {
      if (focus_ == Focus::Clear && had_existing_) {
        Commit(std::nullopt);
      } else if (focus_ == Focus::Cancel) {
        Close();
      } else {
        Commit(BuildTimestamp());
      }
      return true;
    }
    if (event.is_character() && event.character().size() == 1) {
      const char ch = event.character()[0];
      if (ch >= '0' && ch <= '9' &&
          (focus_ == Focus::Hour || focus_ == Focus::Minute)) {
        const int d = ch - '0';
        if (focus_ == Focus::Hour) {
          if (digit_buf_ < 0) {
            hour_ = d;
            if (d >= 3) {
              digit_buf_ = -1;
              focus_ = Focus::Minute;
            } else {
              digit_buf_ = d;
            }
          } else {
            const int v = digit_buf_ * 10 + d;
            if (v <= 23) {
              hour_ = v;
              digit_buf_ = -1;
              focus_ = Focus::Minute;
            } else {
              hour_ = d;
              digit_buf_ = (d <= 2) ? d : -1;
            }
          }
        } else {
          if (digit_buf_ < 0) {
            minute_ = d;
            digit_buf_ = (d <= 5) ? d : -1;
          } else {
            minute_ = digit_buf_ * 10 + d;
            digit_buf_ = -1;
          }
        }
        return true;
      }
      if (ch == '[') {
        digit_buf_ = -1;
        ShiftMonths(-1);
        return true;
      }
      if (ch == ']') {
        digit_buf_ = -1;
        ShiftMonths(1);
        return true;
      }
      if (ch == 't' || ch == 'T') {
        digit_buf_ = -1;
        const auto t = org::MakeLocalTimestamp(
            std::chrono::system_clock::now(), true, true);
        year_ = t.year;
        month_ = t.month;
        day_ = t.day;
        return true;
      }
      if (ch == 'q') {
        Close();
        return true;
      }
    }

    digit_buf_ = -1;
    switch (focus_) {
      case Focus::Calendar:
        if (event == Event::ArrowLeft) ShiftDays(-1);
        else if (event == Event::ArrowRight) ShiftDays(1);
        else if (event == Event::ArrowUp) ShiftDays(-7);
        else if (event == Event::ArrowDown) ShiftDays(7);
        else if (event == Event::PageUp) ShiftMonths(-1);
        else if (event == Event::PageDown) ShiftMonths(1);
        break;
      case Focus::Hour:
        if (event == Event::ArrowUp) hour_ = (hour_ + 1) % 24;
        else if (event == Event::ArrowDown) hour_ = (hour_ + 23) % 24;
        else if (event == Event::ArrowRight) focus_ = Focus::Minute;
        else if (event == Event::ArrowLeft) focus_ = Focus::Calendar;
        break;
      case Focus::Minute:
        if (event == Event::ArrowUp) minute_ = (minute_ + 1) % 60;
        else if (event == Event::ArrowDown) minute_ = (minute_ + 59) % 60;
        else if (event == Event::PageUp) minute_ = (minute_ + 5) % 60;
        else if (event == Event::PageDown) minute_ = (minute_ + 55) % 60;
        else if (event == Event::ArrowLeft) focus_ = Focus::Hour;
        else if (event == Event::ArrowRight) focus_ = Focus::Repeat;
        break;
      case Focus::Repeat:
        if (event == Event::ArrowLeft || event == Event::ArrowUp) step_repeat(-1);
        else if (event == Event::ArrowRight || event == Event::ArrowDown ||
                 event == Event::Character(' '))
          step_repeat(1);
        break;
      case Focus::Apply:
      case Focus::Clear:
      case Focus::Cancel:
        if (event == Event::ArrowLeft || event == Event::ArrowUp) step_focus(-1);
        else if (event == Event::ArrowRight || event == Event::ArrowDown)
          step_focus(1);
        break;
    }
    return true;
  }

 private:
  enum class Focus { Calendar, Hour, Minute, Repeat, Apply, Clear, Cancel };

  void ShiftDays(int delta_days) {
    std::tm tm{};
    tm.tm_year = year_ - 1900;
    tm.tm_mon = month_ - 1;
    tm.tm_mday = day_ + delta_days;
    tm.tm_hour = 12;
    tm.tm_isdst = -1;
    const std::time_t tt = std::mktime(&tm);
    std::tm out{};
    if (tt != static_cast<std::time_t>(-1) && ::localtime_r(&tt, &out)) {
      const int y = out.tm_year + 1900;
      if (y >= 1970 && y <= 9999) {
        year_ = y;
        month_ = out.tm_mon + 1;
        day_ = out.tm_mday;
      }
    }
  }

  void ShiftMonths(int delta_months) {
    int zero = year_ * 12 + (month_ - 1) + delta_months;
    zero = std::clamp(zero, 1970 * 12, 9999 * 12 + 11);
    year_ = zero / 12;
    month_ = (zero % 12) + 1;
    day_ = std::min(day_, DaysInMonth(year_, month_));
  }

  org::OrgTimestamp BuildTimestamp() const {
    org::OrgTimestamp ts;
    ts.active = true;
    ts.year = year_;
    ts.month = month_;
    ts.day = std::clamp(day_, 1, DaysInMonth(year_, month_));
    ts.hour = std::clamp(hour_, 0, 23);
    ts.minute = std::clamp(minute_, 0, 59);
    ts.has_time = true;
    if (rep_idx_ >= 0 && rep_idx_ < static_cast<int>(repeaters_.size())) {
      ts.repeater = repeaters_[static_cast<size_t>(rep_idx_)];
    }
    ts.raw = org::FormatOrgTimestamp(ts);
    if (const auto validated = org::ParseOrgTimestamp(ts.raw)) {
      return *validated;
    }
    return ts;
  }

  void LoadField(int kind) {
    kind_ = (kind == 1) ? 1 : 0;
    rep_idx_ = 0;
    const auto& existing =
        (kind_ == 1) ? spec_.existing_deadline : spec_.existing_scheduled;
    if (existing.has_value()) {
      had_existing_ = true;
      year_ = existing->year;
      month_ = existing->month;
      day_ = existing->day;
      hour_ = existing->has_time ? existing->hour : 0;
      minute_ = existing->has_time ? existing->minute : 0;
      if (existing->repeater.Valid()) {
        const auto& rep = existing->repeater;
        int found = -1;
        for (size_t i = 0; i < repeaters_.size(); ++i) {
          const auto& r = repeaters_[i];
          if (r.kind == rep.kind && r.amount == rep.amount &&
              r.unit == rep.unit) {
            found = static_cast<int>(i);
            break;
          }
        }
        if (found < 0) {
          found = static_cast<int>(repeaters_.size());
          repeaters_.push_back(rep);
        }
        rep_idx_ = found;
      }
    } else {
      had_existing_ = false;
      const auto def_ts = org::MakeLocalTimestamp(
          std::chrono::system_clock::now() + std::chrono::minutes(15),
          /*active=*/true, /*has_time=*/true);
      year_ = def_ts.year;
      month_ = def_ts.month;
      day_ = def_ts.day;
      hour_ = def_ts.hour;
      minute_ = def_ts.minute;
    }
    if (!had_existing_ && focus_ == Focus::Clear) {
      focus_ = Focus::Calendar;
    }
    digit_buf_ = -1;
  }

  void Commit(const std::optional<org::OrgTimestamp>& ts) {
    const std::string target = spec_.target_node_id;
    const int k = kind_;
    auto cb = std::move(spec_.on_commit);
    Close();
    if (cb) {
      cb(target, k, ts);
    }
  }

  ScheduleModalSpec spec_;
  bool open_ = true;
  int kind_ = 0;
  bool had_existing_ = false;
  int year_ = 2026;
  int month_ = 1;
  int day_ = 1;
  int hour_ = 9;
  int minute_ = 0;
  int rep_idx_ = 0;
  int digit_buf_ = -1;
  Focus focus_ = Focus::Calendar;
  std::vector<org::OrgRepeater> repeaters_;

  ftxui::Box box_ = kEmptyBox;
  ftxui::Box cal_box_ = kEmptyBox;
  ftxui::Box tab_sched_box_ = kEmptyBox;
  ftxui::Box tab_dead_box_ = kEmptyBox;
  ftxui::Box prev_month_box_ = kEmptyBox;
  ftxui::Box next_month_box_ = kEmptyBox;
  ftxui::Box hour_box_ = kEmptyBox;
  ftxui::Box hour_up_box_ = kEmptyBox;
  ftxui::Box hour_down_box_ = kEmptyBox;
  ftxui::Box min_box_ = kEmptyBox;
  ftxui::Box min_up_box_ = kEmptyBox;
  ftxui::Box min_down_box_ = kEmptyBox;
  ftxui::Box rep_box_ = kEmptyBox;
  ftxui::Box rep_prev_box_ = kEmptyBox;
  ftxui::Box rep_next_box_ = kEmptyBox;
  ftxui::Box apply_box_ = kEmptyBox;
  ftxui::Box clear_box_ = kEmptyBox;
  ftxui::Box cancel_box_ = kEmptyBox;
  std::array<ftxui::Box, 32> day_boxes_{};
};

}  // namespace

std::unique_ptr<IModal> MakeScheduleModal(ScheduleModalSpec spec) {
  return std::make_unique<ScheduleModal>(std::move(spec));
}

}  // namespace orgness::ui
