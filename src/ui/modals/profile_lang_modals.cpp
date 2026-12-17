#include "ui/modals/profile_lang_modals.hpp"

#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/component/mouse.hpp"
#include "ftxui-kitty/screen/box.hpp"
#include "ui/ftxui_factories.hpp"
#include "ui/platform_io.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace orgness::ui {

namespace {

class LanguageModal final : public IModal {
 public:
  LanguageModal(Lang current, std::function<void(Lang)> on_apply)
      : current_(current),
        choice_(current == Lang::Ru ? 1 : 0),
        on_apply_(std::move(on_apply)) {}

  std::string_view Id() const noexcept override { return "language"; }
  ModalFlags Flags() const noexcept override {
    return ModalFlags::PausesMedia | ModalFlags::BlocksCaretBlink;
  }
  bool IsOpen() const noexcept override { return open_; }

  void Close() override {
    open_ = false;
    box_ = kEmptyBox;
    en_box_ = kEmptyBox;
    ru_box_ = kEmptyBox;
  }

  ftxui::Element Render(ftxui::Element background,
                        int /*term_cols*/,
                        int /*term_rows*/) override {
    using namespace ftxui;
    auto make_row = [&](int idx, TextKey key) {
      const bool active = (idx == (current_ == Lang::Ru ? 1 : 0));
      const bool selected = (idx == choice_);
      const std::string label =
          std::string(active ? " ● " : "   ") + std::string(Tr(current_, key)) +
          " ";
      Element el = hbox({text(label), filler()}) | size(WIDTH, GREATER_THAN, 18);
      if (selected) {
        el = std::move(el) | bold | inverted;
      } else if (active) {
        el = std::move(el) | color(Color::CyanLight);
      }
      return el;
    };

    Element body = vbox({
        make_row(0, TextKey::LangEnglish) | reflect(en_box_),
        make_row(1, TextKey::LangRussian) | reflect(ru_box_),
    });
    return ModalFrameBuilder()
        .Title(std::string(Tr(current_, TextKey::LangTitle)))
        .Accent(Color::White)
        .Background(Color::RGB(22, 24, 30))
        .ReflectBox(&box_)
        .Overlay(std::move(background), std::move(body));
  }

  bool OnEvent(ftxui::Event event) override {
    using namespace ftxui;
    if (event == Event::Custom) {
      return false;
    }
    if (event.is_mouse()) {
      const auto& m = event.mouse();
      if (m.motion == Mouse::Moved) {
        if (HitBox(en_box_, m.x, m.y)) {
          choice_ = 0;
        } else if (HitBox(ru_box_, m.x, m.y)) {
          choice_ = 1;
        }
        return true;
      }
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
        if (HitBox(en_box_, m.x, m.y)) {
          Apply(Lang::En);
        } else if (HitBox(ru_box_, m.x, m.y)) {
          Apply(Lang::Ru);
        } else if (HasRenderedBox(box_) && !box_.Contain(m.x, m.y)) {
          Close();
        }
        return true;
      }
      return true;
    }
    if (event == Event::Escape || event == Event::Character('q') ||
        IsAltLetter(event, 't')) {
      Close();
      return true;
    }
    if (event == Event::ArrowUp || event == Event::ArrowDown ||
        event == Event::ArrowLeft || event == Event::ArrowRight ||
        event == Event::Tab || event == Event::TabReverse ||
        event == Event::Character('j') || event == Event::Character('k')) {
      choice_ = 1 - choice_;
      return true;
    }
    if (event == Event::Return) {
      Apply(choice_ == 1 ? Lang::Ru : Lang::En);
      return true;
    }
    return true;
  }

 private:
  void Apply(Lang next) {
    auto cb = std::move(on_apply_);
    Close();
    if (cb) {
      cb(next);
    }
  }

  bool open_ = true;
  Lang current_ = Lang::En;
  int choice_ = 0;
  std::function<void(Lang)> on_apply_;
  ftxui::Box box_ = kEmptyBox;
  ftxui::Box en_box_ = kEmptyBox;
  ftxui::Box ru_box_ = kEmptyBox;
};

class ProfileModal final : public IModal {
 public:
  explicit ProfileModal(ProfileModalSpec spec) : spec_(std::move(spec)) {
    const bool can_branch = !spec_.branch_target_id.empty();
    scope_ = (can_branch && !spec_.branch_profile.empty()) ? 1 : 0;
    SyncChoiceToActive();
  }

  std::string_view Id() const noexcept override { return "profile"; }
  ModalFlags Flags() const noexcept override {
    return ModalFlags::PausesMedia | ModalFlags::BlocksCaretBlink;
  }
  bool IsOpen() const noexcept override { return open_; }

  void Close() override {
    open_ = false;
    box_ = kEmptyBox;
    tab_boxes_.clear();
    row_boxes_.clear();
  }

  ftxui::Element Render(ftxui::Element background,
                        int /*term_cols*/,
                        int /*term_rows*/) override {
    using namespace ftxui;
    const bool can_branch = !spec_.branch_target_id.empty();
    const std::string cur_prof = ActiveProfileForScope();
    const bool has_clear = !cur_prof.empty();
    const size_t n_prof = spec_.global_config.profiles.size();
    const size_t total_rows = n_prof + (has_clear ? 1 : 0);
    row_boxes_.assign(total_rows, kEmptyBox);

    std::vector<std::string> tabs = {
        std::string(Tr(spec_.lang, TextKey::ProfileScopeSession))};
    if (can_branch) {
      tabs.push_back(std::string(Tr(spec_.lang, TextKey::ProfileScopeBranch)));
    }

    Elements rows;
    rows.push_back(MakeTabBar(tabs, scope_, &tab_boxes_, Color::CyanLight));
    rows.push_back(text(""));

    if (total_rows == 0) {
      rows.push_back(
          text(std::string(Tr(spec_.lang, TextKey::ProfileEmptyHint))) | dim);
      rows.push_back(text(spec_.global_config.source_path.string()) |
                     color(Color::CyanLight));
    } else {
      for (size_t i = 0; i < n_prof; ++i) {
        const auto& p = spec_.global_config.profiles[i];
        const bool active = util::EqualsIgnoreCaseAscii(p.name, cur_prof);
        const bool selected = (static_cast<int>(i) == choice_);
        std::string subtitle;
        if (const auto prov = p.Get("PROVIDER")) {
          subtitle += std::string(*prov);
        }
        if (const auto mod = p.Get("MODEL")) {
          if (!subtitle.empty()) subtitle += "/";
          subtitle += std::string(*mod);
        }
        const std::string left =
            std::string(active ? " ● " : "   ") + p.name + "  ";
        Element row_el = hbox({
                             text(left),
                             filler(),
                             text(subtitle + " ") | dim,
                         }) |
                         size(WIDTH, GREATER_THAN, 42);
        if (selected) {
          row_el = std::move(row_el) | bold | inverted;
        } else if (active) {
          row_el = std::move(row_el) | color(Color::CyanLight);
        }
        rows.push_back(std::move(row_el) | reflect(row_boxes_[i]));
      }
      if (has_clear) {
        const size_t idx = n_prof;
        const bool selected = (static_cast<int>(idx) == choice_);
        Element row_el =
            hbox({text("   " +
                       std::string(Tr(spec_.lang, TextKey::ProfileClearOption)) +
                       " "),
                  filler()}) |
            size(WIDTH, GREATER_THAN, 42);
        if (selected) {
          row_el = std::move(row_el) | bold | inverted;
        } else {
          row_el = std::move(row_el) | color(Color::RGB(248, 113, 113));
        }
        rows.push_back(std::move(row_el) | reflect(row_boxes_[idx]));
      }
    }

    return ModalFrameBuilder()
        .Title(std::string(Tr(spec_.lang, TextKey::ProfileTitle)))
        .Accent(Color::White)
        .Background(Color::RGB(22, 24, 30))
        .ReflectBox(&box_)
        .Overlay(std::move(background), vbox(std::move(rows)));
  }

  bool OnEvent(ftxui::Event event) override {
    using namespace ftxui;
    if (event == Event::Custom) {
      return false;
    }
    const bool can_branch = !spec_.branch_target_id.empty();
    const bool has_clear = !ActiveProfileForScope().empty();
    const int n_prof = static_cast<int>(spec_.global_config.profiles.size());
    const int total = n_prof + (has_clear ? 1 : 0);

    if (event.is_mouse()) {
      const auto& m = event.mouse();
      if (m.motion == Mouse::Moved) {
        for (size_t i = 0; i < row_boxes_.size(); ++i) {
          if (HitBox(row_boxes_[i], m.x, m.y)) {
            choice_ = static_cast<int>(i);
            break;
          }
        }
        return true;
      }
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
        if (!tab_boxes_.empty() && HitBox(tab_boxes_[0], m.x, m.y)) {
          scope_ = 0;
          SyncChoiceToActive();
          return true;
        }
        if (can_branch && tab_boxes_.size() > 1 &&
            HitBox(tab_boxes_[1], m.x, m.y)) {
          scope_ = 1;
          SyncChoiceToActive();
          return true;
        }
        for (size_t i = 0; i < row_boxes_.size(); ++i) {
          if (HitBox(row_boxes_[i], m.x, m.y)) {
            SelectRow(static_cast<int>(i));
            return true;
          }
        }
        if (HasRenderedBox(box_) && !box_.Contain(m.x, m.y)) {
          Close();
        }
      }
      return true;
    }
    if (event == Event::Escape || event == Event::Character('q') ||
        IsAltLetter(event, 'g')) {
      Close();
      return true;
    }
    if (can_branch &&
        (event == Event::Tab || event == Event::TabReverse ||
         event == Event::ArrowLeft || event == Event::ArrowRight)) {
      scope_ = 1 - scope_;
      SyncChoiceToActive();
      return true;
    }
    if (total > 0 &&
        (event == Event::ArrowUp || event == Event::Character('k'))) {
      choice_ = (choice_ + total - 1) % total;
      return true;
    }
    if (total > 0 &&
        (event == Event::ArrowDown || event == Event::Character('j'))) {
      choice_ = (choice_ + 1) % total;
      return true;
    }
    if (event == Event::Return && total > 0) {
      SelectRow(std::clamp(choice_, 0, total - 1));
      return true;
    }
    return true;
  }

 private:
  const std::string& ActiveProfileForScope() const {
    return (scope_ == 1) ? spec_.branch_profile : spec_.session_profile;
  }

  void SyncChoiceToActive() {
    const std::string& cur = ActiveProfileForScope();
    choice_ = 0;
    for (size_t i = 0; i < spec_.global_config.profiles.size(); ++i) {
      if (util::EqualsIgnoreCaseAscii(spec_.global_config.profiles[i].name, cur)) {
        choice_ = static_cast<int>(i);
        break;
      }
    }
  }

  void SelectRow(int idx) {
    const int n_prof = static_cast<int>(spec_.global_config.profiles.size());
    std::string chosen;
    if (idx >= 0 && idx < n_prof) {
      chosen = spec_.global_config.profiles[static_cast<size_t>(idx)].name;
    }
    const int scope = scope_;
    const std::string target = spec_.branch_target_id;
    auto cb = std::move(spec_.on_apply);
    Close();
    if (cb) {
      cb(scope, target, chosen);
    }
  }

  ProfileModalSpec spec_;
  bool open_ = true;
  int scope_ = 0;
  int choice_ = 0;
  ftxui::Box box_ = kEmptyBox;
  std::vector<ftxui::Box> tab_boxes_;
  std::vector<ftxui::Box> row_boxes_;
};

}  // namespace

std::unique_ptr<IModal> MakeLanguageModal(
    Lang current_lang,
    std::function<void(Lang next_lang)> on_apply) {
  return std::make_unique<LanguageModal>(current_lang, std::move(on_apply));
}

std::unique_ptr<IModal> MakeProfileModal(ProfileModalSpec spec) {
  return std::make_unique<ProfileModal>(std::move(spec));
}

}  // namespace orgness::ui
