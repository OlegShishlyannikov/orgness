#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ftxui-kitty/dom/elements.hpp"
#include "ftxui-kitty/screen/box.hpp"
#include "ftxui-kitty/screen/color.hpp"
#include "ui/modal.hpp"

namespace orgness::ui {

// Sentinel unrendered Box (x_min > x_max, y_min > y_max). Unlike default
// ftxui::Box{} (0..0, 0..0), it never reports a false hit at (0, 0) before the
// first Render() pass populates reflect() coordinates.
inline constexpr ftxui::Box kEmptyBox{
    .x_min = 1,
    .x_max = 0,
    .y_min = 1,
    .y_max = 0,
};

[[nodiscard]] constexpr bool HasRenderedBox(const ftxui::Box& b) noexcept {
  return b.x_min <= b.x_max && b.y_min <= b.y_max;
}

[[nodiscard]] inline bool HitBox(const ftxui::Box& b, int x, int y) {
  return HasRenderedBox(b) && b.Contain(x, y);
}

// Plain aggregate options for modal framing (Boost.PFR & designated-init ready).
struct ModalFrameOptions {
  std::string title;
  std::string subtitle;
  std::string hint;
  int width = 0;       // <= 0 lets FTXUI size to content
  int min_width = 0;
  int max_width = 0;
  int height = 0;      // <= 0 lets FTXUI size to content
  ftxui::Color accent = ftxui::Color::Cyan;
  ftxui::Color bg = ftxui::Color::RGB(18, 20, 26);
  bool pad_x = true;
  bool pad_y = true;
};

// C++23 fluent builder using explicit object parameter (`deducing this`).
class ModalFrameBuilder {
 public:
  template <typename Self>
  Self&& Title(this Self&& self, std::string title) {
    self.opts_.title = std::move(title);
    return std::forward<Self>(self);
  }

  template <typename Self>
  Self&& Subtitle(this Self&& self, std::string subtitle) {
    self.opts_.subtitle = std::move(subtitle);
    return std::forward<Self>(self);
  }

  template <typename Self>
  Self&& Hint(this Self&& self, std::string hint) {
    self.opts_.hint = std::move(hint);
    return std::forward<Self>(self);
  }

  template <typename Self>
  Self&& Width(this Self&& self, int width) {
    self.opts_.width = width;
    return std::forward<Self>(self);
  }

  template <typename Self>
  Self&& MinWidth(this Self&& self, int min_width) {
    self.opts_.min_width = min_width;
    return std::forward<Self>(self);
  }

  template <typename Self>
  Self&& MaxWidth(this Self&& self, int max_width) {
    self.opts_.max_width = max_width;
    return std::forward<Self>(self);
  }

  template <typename Self>
  Self&& Height(this Self&& self, int height) {
    self.opts_.height = height;
    return std::forward<Self>(self);
  }

  template <typename Self>
  Self&& Accent(this Self&& self, ftxui::Color accent) {
    self.opts_.accent = accent;
    return std::forward<Self>(self);
  }

  template <typename Self>
  Self&& Background(this Self&& self, ftxui::Color bg) {
    self.opts_.bg = bg;
    return std::forward<Self>(self);
  }

  template <typename Self>
  Self&& Padding(this Self&& self, bool pad_x, bool pad_y) {
    self.opts_.pad_x = pad_x;
    self.opts_.pad_y = pad_y;
    return std::forward<Self>(self);
  }

  template <typename Self>
  Self&& ReflectBox(this Self&& self, ftxui::Box* box) {
    self.box_ = box;
    return std::forward<Self>(self);
  }

  [[nodiscard]] ftxui::Element Build(ftxui::Element body) const;
  [[nodiscard]] ftxui::Element Overlay(ftxui::Element background,
                                       ftxui::Element body) const;

 private:
  ModalFrameOptions opts_{};
  ftxui::Box* box_ = nullptr;
};

[[nodiscard]] ftxui::Element MakeModalFrame(const ModalFrameOptions& options,
                                            ftxui::Element body,
                                            ftxui::Box* box_out = nullptr);

struct SelectableRow {
  std::string label = {};
  std::string right_badge = {};
  std::string detail = {};
  bool dim_row = false;
  std::optional<bool> checked = std::nullopt;  // nullopt => no checkbox prefix
  ftxui::Color active_bg = ftxui::Color::Cyan;
};

struct SelectableListOptions {
  int visible_rows = 12;
  int scroll_offset = 0;
  int selected_index = 0;
  std::string empty_text = {};
  ftxui::Color active_fg = ftxui::Color::Black;
};

// Renders a scrollable selectable list and populates `row_boxes_out` (indexed
// relative to the visible window) for mouse click hit-testing.
[[nodiscard]] ftxui::Element MakeSelectableList(
    const std::vector<SelectableRow>& rows,
    const SelectableListOptions& opts,
    std::vector<ftxui::Box>* row_boxes_out = nullptr);

[[nodiscard]] ftxui::Element MakeTabBar(
    const std::vector<std::string>& tabs,
    int active_index,
    std::vector<ftxui::Box>* tab_boxes_out = nullptr,
    ftxui::Color active_bg = ftxui::Color::Cyan);

struct ActionButton {
  std::string label;
  ftxui::Color active_bg = ftxui::Color::Cyan;
  ftxui::Box* box_out = nullptr;
};

[[nodiscard]] ftxui::Element MakeActionRow(
    const std::vector<ActionButton>& buttons,
    int selected_index);

// Generic confirmation modal factory (2-button Confirm/Cancel dialog) used by
// revert-checkpoint and create-CWD dialogs.
struct ConfirmModalSpec {
  std::string id;
  std::string title;
  std::vector<std::string> body_lines;
  std::string confirm_label;
  std::string cancel_label;
  std::string hint;
  ftxui::Color accent = ftxui::Color::Yellow;
  ftxui::Color confirm_bg = ftxui::Color::Yellow;
  ModalFlags flags = ModalFlags::PausesMedia | ModalFlags::BlocksCaretBlink;
  int default_choice = 0;  // 0 = confirm, 1 = cancel
  std::function<void()> on_confirm;
  std::function<void()> on_cancel;
};

[[nodiscard]] std::unique_ptr<IModal> MakeConfirmModal(ConfirmModalSpec spec);

struct FooterState {
  std::string left_note = {};
  std::string right_note = {};
  std::string right_alert = {};
};

[[nodiscard]] ftxui::Element MakeStatusFooter(const FooterState& state);

struct PromptBarState {
  std::string prefix;
  std::string text;
  int cursor_pos = 0;
  std::string right_count;
  int term_cols = 80;
  bool caret_visible = true;
};

[[nodiscard]] ftxui::Element RenderPromptLine(std::string_view buf,
                                              int cursor_pos,
                                              int avail_cols,
                                              bool caret_on);

[[nodiscard]] ftxui::Element MakePromptBar(const PromptBarState& state);

[[nodiscard]] ftxui::Element MakeScrollbar(int total_rows,
                                           int viewport_rows,
                                           int scroll_y,
                                           bool dragging,
                                           ftxui::Box* box_out = nullptr);

// Value payload describing which vertical indent guide bars ("┃") are active
// (belong to Org blocks enclosing the cursor) for each visible viewport row.
struct ActiveGuideOverlay {
  int indent_step = 2;
  ftxui::Color bg = ftxui::Color::RGB(66, 70, 78);
  std::vector<uint64_t> active_guide_masks;
};

// Decorates a rendered OrgView element by applying `overlay.bg` to every active
// vertical indent guide bar ("┃") in-place on the FTXUI screen grid.
[[nodiscard]] ftxui::Element HighlightActiveIndentGuides(
    ftxui::Element child,
    ActiveGuideOverlay overlay);

}  // namespace orgness::ui
