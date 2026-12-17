#include "ui/ftxui_factories.hpp"

#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/component/mouse.hpp"
#include "ftxui-kitty/dom/node.hpp"
#include "ftxui-kitty/screen/screen.hpp"
#include "ftxui-kitty/screen/string.hpp"
#include "ui/platform_io.hpp"

#include <algorithm>
#include <bit>
#include <ranges>
#include <utility>

namespace orgness::ui {

namespace {

class ConfirmModal final : public IModal {
 public:
  explicit ConfirmModal(ConfirmModalSpec spec)
      : spec_(std::move(spec)), choice_(std::clamp(spec_.default_choice, 0, 1)) {}

  std::string_view Id() const noexcept override { return spec_.id; }
  ModalFlags Flags() const noexcept override { return spec_.flags; }
  bool IsOpen() const noexcept override { return open_; }

  void Close() override {
    if (!open_) {
      return;
    }
    open_ = false;
    box_ = kEmptyBox;
    confirm_box_ = kEmptyBox;
    cancel_box_ = kEmptyBox;
  }

  ftxui::Element Render(ftxui::Element background,
                        int term_cols,
                        int /*term_rows*/) override {
    using namespace ftxui;
    const int max_w = std::clamp(term_cols - 8, 28, 84);
    Elements content;
    for (const auto& line : spec_.body_lines) {
      content.push_back(
          text(TruncateDisplayCols(line, std::max(10, max_w - 4))));
    }
    content.push_back(text(""));
    content.push_back(MakeActionRow(
        {
            ActionButton{spec_.confirm_label, spec_.confirm_bg, &confirm_box_},
            ActionButton{spec_.cancel_label, Color::GrayLight, &cancel_box_},
        },
        choice_));

    return ModalFrameBuilder()
        .Title(spec_.title)
        .Hint(spec_.hint)
        .Accent(spec_.accent)
        .MaxWidth(max_w)
        .ReflectBox(&box_)
        .Overlay(std::move(background), vbox(std::move(content)));
  }

  bool OnEvent(ftxui::Event event) override {
    using namespace ftxui;
    if (event == Event::Custom) {
      return false;
    }
    if (event.is_mouse()) {
      const auto& m = event.mouse();
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
        if (HitBox(confirm_box_, m.x, m.y)) {
          TriggerConfirm();
          return true;
        }
        if (HitBox(cancel_box_, m.x, m.y) ||
            (HasRenderedBox(box_) && !box_.Contain(m.x, m.y))) {
          TriggerCancel();
          return true;
        }
      }
      return true;
    }
    if (event == Event::Escape || event == Event::Character("n") ||
        event == Event::Character("N") || event == Event::Character("н") ||
        event == Event::Character("Н") || event == Event::Character("q") ||
        event == Event::CtrlG) {
      TriggerCancel();
      return true;
    }
    if (event == Event::ArrowLeft || event == Event::Character("h")) {
      choice_ = 0;
      return true;
    }
    if (event == Event::ArrowRight || event == Event::Character("l")) {
      choice_ = 1;
      return true;
    }
    if (event == Event::Tab || event == Event::TabReverse) {
      choice_ = 1 - choice_;
      return true;
    }
    if (event == Event::Character("y") || event == Event::Character("Y") ||
        event == Event::Character("д") || event == Event::Character("Д")) {
      TriggerConfirm();
      return true;
    }
    if (event == Event::Return) {
      if (choice_ == 0) {
        TriggerConfirm();
      } else {
        TriggerCancel();
      }
      return true;
    }
    return true;
  }

 private:
  void TriggerConfirm() {
    auto cb = std::move(spec_.on_confirm);
    Close();
    if (cb) {
      cb();
    }
  }

  void TriggerCancel() {
    auto cb = std::move(spec_.on_cancel);
    Close();
    if (cb) {
      cb();
    }
  }

  ConfirmModalSpec spec_;
  bool open_ = true;
  int choice_ = 0;
  ftxui::Box box_ = kEmptyBox;
  ftxui::Box confirm_box_ = kEmptyBox;
  ftxui::Box cancel_box_ = kEmptyBox;
};

}  // namespace

ftxui::Element ModalFrameBuilder::Build(ftxui::Element body) const {
  return MakeModalFrame(opts_, std::move(body), box_);
}

ftxui::Element ModalFrameBuilder::Overlay(ftxui::Element background,
                                          ftxui::Element body) const {
  return ftxui::dbox({std::move(background), Build(std::move(body))});
}

ftxui::Element MakeModalFrame(const ModalFrameOptions& options,
                              ftxui::Element body,
                              ftxui::Box* box_out) {
  using namespace ftxui;
  Elements rows;
  if (!options.title.empty()) {
    Elements header = {text(options.title) | bold | color(options.accent)};
    if (!options.subtitle.empty()) {
      header.push_back(text("  "));
      header.push_back(text(options.subtitle) | dim);
    }
    rows.push_back(hbox(std::move(header)));
    rows.push_back(text(""));
  }
  rows.push_back(std::move(body));
  if (!options.hint.empty()) {
    rows.push_back(text(""));
    rows.push_back(text(options.hint) | dim);
  }

  Element inner = vbox(std::move(rows));
  if (options.pad_x) {
    inner = hbox({text("  "), std::move(inner) | xflex, text("  ")});
  }
  if (options.pad_y) {
    inner = vbox({text(""), std::move(inner), text("")});
  }
  if (options.width > 0) {
    inner = std::move(inner) | size(WIDTH, EQUAL, options.width);
  } else {
    if (options.min_width > 0) {
      inner = std::move(inner) | size(WIDTH, GREATER_THAN, options.min_width);
    }
    if (options.max_width > 0) {
      inner = std::move(inner) | size(WIDTH, LESS_THAN, options.max_width);
    }
  }
  if (options.height > 0) {
    inner = std::move(inner) | size(HEIGHT, EQUAL, options.height);
  }
  inner = std::move(inner) | bgcolor(options.bg);
  if (box_out != nullptr) {
    inner = std::move(inner) | reflect(*box_out);
  }
  return std::move(inner) | clear_under | center;
}

ftxui::Element MakeSelectableList(const std::vector<SelectableRow>& rows,
                                  const SelectableListOptions& opts,
                                  std::vector<ftxui::Box>* row_boxes_out) {
  using namespace ftxui;
  const int total = static_cast<int>(rows.size());
  if (total == 0) {
    if (row_boxes_out) {
      row_boxes_out->clear();
    }
    return text(opts.empty_text.empty() ? "(empty)" : opts.empty_text) | dim;
  }

  const int visible = std::max(1, opts.visible_rows);
  const int start = std::clamp(opts.scroll_offset, 0, std::max(0, total - 1));
  const int end = std::min(total, start + visible);
  const int count = end - start;

  if (row_boxes_out) {
    row_boxes_out->assign(static_cast<size_t>(count), kEmptyBox);
  }

  Elements elems;
  elems.reserve(static_cast<size_t>(count));
  for (int idx : std::views::iota(start, end)) {
    const auto& row = rows[static_cast<size_t>(idx)];
    const bool selected = (idx == opts.selected_index);
    std::string prefix = selected ? "▸ " : "  ";
    if (row.checked.has_value()) {
      prefix += *row.checked ? "[x] " : "[ ] ";
    }
    Elements cols;
    cols.push_back(text(prefix + row.label));
    if (!row.right_badge.empty()) {
      cols.push_back(filler());
      cols.push_back(text(" " + row.right_badge) | dim);
    }
    Element line = hbox(std::move(cols));
    if (selected) {
      line = std::move(line) | bold | bgcolor(row.active_bg) |
             color(opts.active_fg);
    } else if (row.dim_row) {
      line = std::move(line) | dim;
    }
    if (!row.detail.empty()) {
      Element detail_el = text("    " + row.detail) | dim;
      line = vbox({std::move(line), std::move(detail_el)});
    }
    if (row_boxes_out) {
      line = std::move(line) |
             reflect((*row_boxes_out)[static_cast<size_t>(idx - start)]);
    }
    elems.push_back(std::move(line));
  }
  return vbox(std::move(elems));
}

ftxui::Element MakeTabBar(const std::vector<std::string>& tabs,
                          int active_index,
                          std::vector<ftxui::Box>* tab_boxes_out,
                          ftxui::Color active_bg) {
  using namespace ftxui;
  if (tab_boxes_out) {
    tab_boxes_out->assign(tabs.size(), kEmptyBox);
  }
  Elements items;
  items.reserve(tabs.size() * 2);
  for (int i : std::views::iota(0, static_cast<int>(tabs.size()))) {
    if (i > 0) {
      items.push_back(text("  "));
    }
    Element el = text(" " + tabs[static_cast<size_t>(i)] + " ");
    if (i == active_index) {
      el = std::move(el) | bold | bgcolor(active_bg) | color(Color::Black);
    } else {
      el = std::move(el) | dim;
    }
    if (tab_boxes_out) {
      el = std::move(el) | reflect((*tab_boxes_out)[static_cast<size_t>(i)]);
    }
    items.push_back(std::move(el));
  }
  return hbox(std::move(items));
}

ftxui::Element MakeActionRow(const std::vector<ActionButton>& buttons,
                             int selected_index) {
  using namespace ftxui;
  Elements items;
  for (int i : std::views::iota(0, static_cast<int>(buttons.size()))) {
    if (i > 0) {
      items.push_back(text("   "));
    }
    const auto& btn = buttons[static_cast<size_t>(i)];
    Element el = text(" " + btn.label + " ");
    if (i == selected_index) {
      el = std::move(el) | bold | bgcolor(btn.active_bg) | color(Color::Black);
    } else {
      el = std::move(el) | dim;
    }
    if (btn.box_out != nullptr) {
      el = std::move(el) | reflect(*btn.box_out);
    }
    items.push_back(std::move(el));
  }
  return hbox(std::move(items));
}

std::unique_ptr<IModal> MakeConfirmModal(ConfirmModalSpec spec) {
  return std::make_unique<ConfirmModal>(std::move(spec));
}

ftxui::Element MakeStatusFooter(const FooterState& state) {
  using namespace ftxui;
  Elements footer;
  if (!state.left_note.empty()) {
    footer.push_back(text(" " + state.left_note) | dim);
  }
  if (!state.right_alert.empty() || !state.right_note.empty()) {
    footer.push_back(filler());
    if (!state.right_alert.empty()) {
      footer.push_back(text(state.right_alert) | bold | color(Color::RedLight));
      footer.push_back(text(state.right_note.empty() ? " " : "  ") | dim);
    }
    if (!state.right_note.empty()) {
      footer.push_back(text(state.right_note + " ") | dim);
    }
  }
  return hbox(std::move(footer));
}

ftxui::Element RenderPromptLine(std::string_view buf,
                                int cursor_pos,
                                int avail_cols,
                                bool caret_on) {
  using namespace ftxui;
  const size_t n = buf.size();
  size_t pos =
      static_cast<size_t>(std::clamp(cursor_pos, 0, static_cast<int>(n)));
  while (pos < n && (static_cast<unsigned char>(buf[pos]) & 0xC0) == 0x80) {
    ++pos;
  }
  size_t glyph_end = pos;
  if (pos < n) {
    glyph_end = pos + 1;
    while (glyph_end < n &&
           (static_cast<unsigned char>(buf[glyph_end]) & 0xC0) == 0x80) {
      ++glyph_end;
    }
  }
  const std::string_view glyph =
      (pos < n) ? buf.substr(pos, glyph_end - pos) : std::string_view(" ");
  const int caret_w = std::max(1, string_width(std::string(glyph)));
  const int limit = std::max(1, avail_cols);
  size_t view_start = 0;
  while (view_start < pos &&
         string_width(std::string(buf.substr(view_start, pos - view_start))) +
                 caret_w >
             limit) {
    ++view_start;
    while (view_start < pos &&
           (static_cast<unsigned char>(buf[view_start]) & 0xC0) == 0x80) {
      ++view_start;
    }
  }
  Elements parts;
  if (pos > view_start) {
    parts.push_back(
        text(std::string(buf.substr(view_start, pos - view_start))));
  }
  Element caret_el = text(std::string(glyph));
  if (caret_on) {
    caret_el = std::move(caret_el) | inverted;
  }
  parts.push_back(std::move(caret_el));
  if (glyph_end < n) {
    parts.push_back(text(std::string(buf.substr(glyph_end))));
  }
  parts.push_back(filler());
  return hbox(std::move(parts));
}

ftxui::Element MakePromptBar(const PromptBarState& state) {
  using namespace ftxui;
  const int avail = std::max(
      1, state.term_cols - string_width(state.prefix) -
             string_width(state.right_count));
  Elements row = {
      text(state.prefix) | dim,
      RenderPromptLine(state.text, state.cursor_pos, avail,
                       state.caret_visible) |
          flex,
  };
  if (!state.right_count.empty()) {
    row.push_back(text(state.right_count) | dim);
  }
  return hbox(std::move(row));
}

ftxui::Element MakeScrollbar(int total_rows,
                             int viewport_rows,
                             int scroll_y,
                             bool dragging,
                             ftxui::Box* box_out) {
  using namespace ftxui;
  const int vp = std::max(1, viewport_rows);
  Elements cells;
  cells.reserve(static_cast<size_t>(vp));
  if (total_rows <= vp) {
    for (int i = 0; i < vp; ++i) {
      cells.push_back(text(" "));
    }
  } else {
    const int thumb_h = std::clamp((vp * vp) / total_rows, 1, vp);
    const int max_scroll = std::max(1, total_rows - vp);
    const int travel = vp - thumb_h;
    const int thumb_top = std::clamp(
        (scroll_y * travel + max_scroll / 2) / max_scroll, 0, travel);
    const Color thumb_color = dragging ? Color::Cyan : Color::GrayDark;
    for (int i = 0; i < vp; ++i) {
      if (i >= thumb_top && i < thumb_top + thumb_h) {
        cells.push_back(text("┃") | color(thumb_color));
      } else {
        cells.push_back(text(" "));
      }
    }
  }
  Element bar = vbox(std::move(cells)) | size(WIDTH, EQUAL, 1) | yflex_grow;
  if (box_out != nullptr) {
    bar = std::move(bar) | reflect(*box_out);
  }
  return bar;
}

namespace {

class ActiveIndentGuideNode final : public ftxui::Node {
 public:
  ActiveIndentGuideNode(ftxui::Element child, ActiveGuideOverlay overlay)
      : ftxui::Node(ftxui::Elements{std::move(child)}),
        overlay_(std::move(overlay)) {}

  void SetBox(ftxui::Box box) override {
    ftxui::Node::SetBox(box);
    if (!children_.empty() && children_[0]) {
      children_[0]->SetBox(box);
    }
  }

  void Render(ftxui::Screen& screen) override {
    ftxui::Node::Render(screen);
    if (overlay_.indent_step <= 0 || overlay_.active_guide_masks.empty()) {
      return;
    }
    const ftxui::Box clip = ftxui::Box::Intersection(box_, screen.stencil);
    if (clip.x_min > clip.x_max || clip.y_min > clip.y_max) {
      return;
    }
    for (int y = clip.y_min; y <= clip.y_max; ++y) {
      const size_t dy = static_cast<size_t>(y - box_.y_min);
      if (dy >= overlay_.active_guide_masks.size()) {
        break;
      }
      uint64_t mask = overlay_.active_guide_masks[dy];
      while (mask != 0) {
        const int g0 = std::countr_zero(mask);
        mask &= (mask - 1);
        const int x = box_.x_min + g0 * overlay_.indent_step;
        if (x < clip.x_min || x > clip.x_max) {
          continue;
        }
        ftxui::Cell& cell = screen.CellAt(x, y);
        if (cell.character == "┃") {
          cell.background_color = overlay_.bg;
        }
      }
    }
  }

 private:
  ActiveGuideOverlay overlay_;
};

}  // namespace

ftxui::Element HighlightActiveIndentGuides(ftxui::Element child,
                                           ActiveGuideOverlay overlay) {
  if (!child || overlay.active_guide_masks.empty()) {
    return child;
  }
  return std::make_shared<ActiveIndentGuideNode>(std::move(child),
                                                 std::move(overlay));
}

}  // namespace orgness::ui
