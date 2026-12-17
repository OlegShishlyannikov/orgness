#include "ui/modals/approval_question_modals.hpp"

#include "ftxui-kitty/component/component.hpp"
#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/component/mouse.hpp"
#include "ftxui-kitty/screen/box.hpp"
#include "ftxui-kitty/screen/string.hpp"
#include "ftxui-org/org_view.hpp"
#include "org/escape.hpp"
#include "ui/ftxui_factories.hpp"
#include "ui/platform_io.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <unordered_set>
#include <utility>
#include <vector>

namespace orgness::ui {

namespace {

std::string SanitizeSingleLine(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  bool prev_space = false;
  for (char c : raw) {
    if (c == '\r' || c == '\n' || c == '\t') {
      if (!out.empty() && !prev_space) {
        out.push_back(' ');
        prev_space = true;
      }
    } else if (c == ' ') {
      if (!out.empty() && !prev_space) {
        out.push_back(' ');
        prev_space = true;
      }
    } else {
      out.push_back(c);
      prev_space = false;
    }
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

std::string InferOrgSrcLang(std::string_view path_str) {
  if (path_str.empty()) {
    return {};
  }
  const std::filesystem::path p(path_str);
  const std::string fname = util::ToLowerAscii(p.filename().string());
  if (fname == "cmakelists.txt") return "cmake";
  if (fname == "makefile" || fname == "gnumakefile") return "make";
  const std::string ext = util::ToLowerAscii(p.extension().string());
  if (ext == ".cpp" || ext == ".cxx" || ext == ".cc" || ext == ".hpp" ||
      ext == ".hxx" || ext == ".hh" || ext == ".h") {
    return "cpp";
  }
  if (ext == ".c") return "c";
  if (ext == ".py") return "python";
  if (ext == ".sh" || ext == ".bash" || ext == ".zsh") return "bash";
  if (ext == ".json") return "json";
  if (ext == ".yaml" || ext == ".yml") return "yaml";
  if (ext == ".toml") return "toml";
  if (ext == ".rs") return "rust";
  if (ext == ".go") return "go";
  if (ext == ".js" || ext == ".mjs" || ext == ".cjs") return "javascript";
  if (ext == ".ts" || ext == ".tsx") return "typescript";
  if (ext == ".cmake") return "cmake";
  if (ext == ".org") return "org";
  if (ext == ".md") return "markdown";
  if (ext == ".sql") return "sql";
  if (ext == ".diff" || ext == ".patch") return "diff";
  return {};
}

void AppendEscapedOrgBlock(std::string& out,
                           std::string_view lang,
                           std::string_view content) {
  if (lang.empty()) {
    out += "#+begin_example\n";
  } else {
    out += "#+begin_src ";
    out.append(lang);
    out.push_back('\n');
  }
  if (!content.empty()) {
    std::string esc = org::EscapeOrgExampleBody(content);
    while (!esc.empty() && esc.back() == '\n') {
      esc.pop_back();
    }
    out += esc;
    out.push_back('\n');
  }
  out += lang.empty() ? "#+end_example\n" : "#+end_src\n";
}

std::string PrefixAllLines(std::string_view text, std::string_view prefix) {
  std::string out;
  out.reserve(text.size() + 32);
  size_t pos = 0;
  while (pos <= text.size()) {
    const size_t nl = text.find('\n', pos);
    const bool eof = (nl == std::string_view::npos);
    std::string_view line = eof ? text.substr(pos) : text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    out.append(prefix);
    out.append(line);
    if (eof) {
      break;
    }
    out.push_back('\n');
    pos = nl + 1;
  }
  return out;
}

std::pair<int, int> ComputeApprovalModalDims(int term_cols, int term_rows) {
  const int safe_cols = std::max(10, term_cols);
  const int safe_rows = std::max(7, term_rows);
  const int max_w = std::min(safe_cols, std::max(10, safe_cols - 4));
  const int modal_w =
      std::clamp(safe_cols - 8, std::min(44, max_w), std::min(96, max_w));
  const int max_h = std::min(safe_rows, std::max(7, safe_rows - 2));
  const int modal_h =
      std::clamp(safe_rows - 6, std::min(12, max_h), std::min(26, max_h));
  return {modal_w, modal_h};
}

class ApprovalModal final : public IModal {
 public:
  explicit ApprovalModal(ApprovalModalSpec spec) : spec_(std::move(spec)) {
    const std::string org_src =
        BuildApprovalOrgSource(spec_.request, spec_.lang);
    view_.SetInlineMediaEnabled(false);
    view_.SetSource(org_src, /*apply_default_folds=*/true);

    const auto& snap = view_.Snapshot();
    const auto& hl = snap.headline_lines;
    view_.SetReadonlyHeadlineLines(
        std::unordered_set<int>(hl.begin(), hl.end()));
    // Collapse secondary subsections (e.g. "** Arguments") by default while
    // keeping the primary "* TOOL ..." heading and command/diff block visible.
    for (int line : hl) {
      if (snap.LineText(line).starts_with("** ")) {
        view_.SetLineFolded(line, true);
      }
    }
    view_.JumpTop();

    ftxui_org::OrgViewCallbacks cbs;
    cbs.on_copy_block = [](const ftxui_org::CodeBlockSpan&,
                           const std::string& content) {
      WriteClipboardText(content);
    };
    cbs.on_copy_selection = [](const std::string& content) {
      WriteClipboardText(content);
    };
    comp_ = ftxui_org::MakeOrgView({
        .model = &view_,
        .callbacks = cbs,
        .width = [this] { return ContentWidth(); },
        .height = [this] { return PaneRows(); },
        .focused = [this] { return open_; },
    });
  }

  std::string_view Id() const noexcept override { return "approval"; }
  ModalFlags Flags() const noexcept override {
    return ModalFlags::PausesMedia | ModalFlags::BlocksCaretBlink;
  }
  bool IsOpen() const noexcept override { return open_; }

  void Close() override {
    open_ = false;
    view_.ClearHoveredLink();
    view_.ClearViewSelection();
    box_ = kEmptyBox;
    scrollbar_box_ = kEmptyBox;
    allow_box_ = kEmptyBox;
    always_box_ = kEmptyBox;
    deny_box_ = kEmptyBox;
  }

  ftxui::Element Render(ftxui::Element background,
                        int term_cols,
                        int term_rows) override {
    using namespace ftxui;
    last_cols_ = term_cols;
    last_rows_ = term_rows;
    const auto tr = [&](TextKey k) { return std::string(Tr(spec_.lang, k)); };
    const auto& ar = spec_.request;
    const auto [modal_w, modal_h] = ComputeApprovalModalDims(term_cols, term_rows);
    const int cw = ContentWidth();
    const int ph = PaneRows();

    // Header row: tool title on the left, truncated cwd on the right.
    const std::string title_str = tr(TextKey::ApprovalTitlePrefix) + ar.tool_name;
    const int title_w = string_width(title_str);
    Elements header_parts = {
        text("  "),
        text(TruncateDisplayCols(title_str, std::max(10, modal_w - 4))) | bold |
            color(Color::RGB(251, 191, 36)),
    };
    if (!ar.workspace_dir.empty()) {
      const int cwd_budget = modal_w - title_w - 11;
      if (cwd_budget >= 8) {
        header_parts.push_back(filler());
        header_parts.push_back(
            text("cwd: " + TruncateDisplayCols(ar.workspace_dir, cwd_budget)) |
            dim);
      }
    }
    header_parts.push_back(text("  "));

    const int total_rows = view_.TotalVisualRows(cw);
    Element org_pane = hbox({
        text("  "),
        comp_->Render() | size(WIDTH, EQUAL, cw) | size(HEIGHT, EQUAL, ph),
        text(" "),
        MakeScrollbar(total_rows, ph, view_.ScrollY(), false, &scrollbar_box_),
        text(" "),
    });

    const std::string allow_txt = tr(TextKey::BtnAllow);
    const std::string always_prefix = tr(TextKey::BtnAlwaysPrefix);
    const std::string deny_txt = tr(TextKey::BtnDeny);
    const std::string always_label =
        ar.suggested_pattern.empty() ? ar.tool_name : ar.suggested_pattern;
    const int fixed_btn_cols = string_width(allow_txt) +
                               string_width(always_prefix) +
                               string_width(deny_txt) + 19;
    const int always_budget = modal_w - fixed_btn_cols;

    Element allow_btn = text(" " + allow_txt + " ");
    Element always_btn =
        (always_budget >= 4)
            ? text(" " + always_prefix + " (" +
                   TruncateDisplayCols(always_label, always_budget) + ") ")
            : text(" " + always_prefix + " ");
    Element deny_btn = text(" " + deny_txt + " ");
    if (choice_ == 0) {
      allow_btn = std::move(allow_btn) | bold | inverted;
    } else if (choice_ == 1) {
      always_btn = std::move(always_btn) | bold | inverted;
    } else {
      deny_btn = std::move(deny_btn) | bold | inverted;
    }

    Element btn_row = hbox({
        text("  "),
        std::move(allow_btn) | reflect(allow_box_),
        text("  "),
        std::move(always_btn) | reflect(always_box_),
        text("  "),
        std::move(deny_btn) | reflect(deny_box_),
        text("  "),
    });
    Element hint_row =
        text("  " +
             TruncateDisplayCols(tr(TextKey::ApprovalHint),
                                 std::max(10, modal_w - 4)) +
             "  ") |
        dim;

    Element modal = vbox({
                        text(""),
                        hbox(std::move(header_parts)),
                        text(""),
                        std::move(org_pane),
                        text(""),
                        std::move(btn_row),
                        std::move(hint_row),
                        text(""),
                    }) |
                    size(WIDTH, EQUAL, modal_w) | size(HEIGHT, EQUAL, modal_h) |
                    bgcolor(Color::RGB(22, 24, 30)) | reflect(box_) |
                    clear_under | center;
    return dbox({std::move(background), std::move(modal)});
  }

  bool OnEvent(ftxui::Event event) override {
    using namespace ftxui;
    if (event == Event::Custom) {
      return false;
    }
    const int cw = ContentWidth();
    const int ph = PaneRows();

    if (event.is_mouse()) {
      if (view_.IsViewSelecting()) {
        comp_->OnEvent(std::move(event));
        return true;
      }
      const auto& m = event.mouse();
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
        if (HitBox(allow_box_, m.x, m.y)) {
          Decide(llm::ApprovalDecision::AllowOnce);
          return true;
        }
        if (HitBox(always_box_, m.x, m.y)) {
          Decide(llm::ApprovalDecision::AllowSession);
          return true;
        }
        if (HitBox(deny_box_, m.x, m.y)) {
          Decide(llm::ApprovalDecision::Deny);
          return true;
        }
        if (HitBox(scrollbar_box_, m.x, m.y)) {
          const int total = view_.TotalVisualRows(cw);
          if (total > ph) {
            const int rel =
                std::clamp(m.y - scrollbar_box_.y_min, 0, std::max(0, ph - 1));
            const int max_scroll = total - ph;
            const int target = (ph > 1) ? (rel * max_scroll) / (ph - 1) : 0;
            view_.SetScrollY(target, cw, ph);
          }
          return true;
        }
      }
      comp_->OnEvent(std::move(event));
      return true;
    }
    if (event == Event::CtrlG) {
      if (spec_.on_cancel_run) {
        spec_.on_cancel_run(spec_.request.assistant_node_id);
      }
      return true;
    }
    if (event == Event::ArrowLeft) {
      choice_ = (choice_ + 2) % 3;
      return true;
    }
    if (event == Event::ArrowRight) {
      choice_ = (choice_ + 1) % 3;
      return true;
    }
    if (event == Event::Return) {
      if (choice_ == 0) Decide(llm::ApprovalDecision::AllowOnce);
      else if (choice_ == 1) Decide(llm::ApprovalDecision::AllowSession);
      else Decide(llm::ApprovalDecision::Deny);
      return true;
    }
    if (event == Event::Character('y') || event == Event::Character('Y') ||
        event == Event::Character("д") || event == Event::Character("Д")) {
      Decide(llm::ApprovalDecision::AllowOnce);
      return true;
    }
    if (event == Event::Character('a') || event == Event::Character('A') ||
        event == Event::Character("в") || event == Event::Character("В")) {
      Decide(llm::ApprovalDecision::AllowSession);
      return true;
    }
    if (event == Event::Escape && view_.IsViewSelecting()) {
      comp_->OnEvent(std::move(event));
      return true;
    }
    if (event == Event::Escape || event == Event::Character('n') ||
        event == Event::Character('N') || event == Event::Character("н") ||
        event == Event::Character("Н")) {
      Decide(llm::ApprovalDecision::Deny);
      return true;
    }
    if (event == Event::Tab || event == Event::Character(' ')) {
      view_.ToggleFoldAtCursor();
      return true;
    }
    if (event == Event::TabReverse) {
      view_.GlobalFoldCycle();
      return true;
    }
    if (event == Event::ArrowUp || event == Event::Character('k')) {
      view_.MoveCursor(-1, cw, ph);
      return true;
    }
    if (event == Event::ArrowDown || event == Event::Character('j')) {
      view_.MoveCursor(1, cw, ph);
      return true;
    }
    const int page = std::max(1, ph - 2);
    if (event == Event::PageUp) {
      view_.PageMove(-page, cw, ph);
      return true;
    }
    if (event == Event::PageDown) {
      view_.PageMove(page, cw, ph);
      return true;
    }
    if (event == Event::Home) {
      view_.JumpTop();
      return true;
    }
    if (event == Event::End) {
      view_.JumpBottom(cw, ph);
      return true;
    }
    if (event == Event::AltC || event == Event::ArrowUpCtrl ||
        event == Event::ArrowDownCtrl) {
      comp_->OnEvent(std::move(event));
      return true;
    }
    return true;
  }

 private:
  int ContentWidth() const {
    return std::max(10, ComputeApprovalModalDims(last_cols_, last_rows_).first - 5);
  }
  int PaneRows() const {
    return std::max(3, ComputeApprovalModalDims(last_cols_, last_rows_).second - 7);
  }

  void Decide(llm::ApprovalDecision d) {
    const uint64_t req_id = spec_.request.id;
    auto cb = std::move(spec_.on_decide);
    Close();
    if (cb) {
      cb(req_id, d);
    }
  }

  ApprovalModalSpec spec_;
  bool open_ = true;
  int choice_ = 0;
  int last_cols_ = 100;
  int last_rows_ = 32;
  ftxui_org::OrgViewModel view_;
  ftxui::Component comp_;
  ftxui::Box box_ = kEmptyBox;
  ftxui::Box scrollbar_box_ = kEmptyBox;
  ftxui::Box allow_box_ = kEmptyBox;
  ftxui::Box always_box_ = kEmptyBox;
  ftxui::Box deny_box_ = kEmptyBox;
};

class QuestionModal final : public IModal {
 public:
  explicit QuestionModal(QuestionModalSpec spec)
      : spec_(std::move(spec)),
        checked_(spec_.request.options.size(), false),
        typing_other_(spec_.request.options.empty()) {}

  std::string_view Id() const noexcept override { return "question"; }
  ModalFlags Flags() const noexcept override {
    return ModalFlags::PausesMedia | ModalFlags::BlocksCaretBlink;
  }
  bool IsOpen() const noexcept override { return open_; }

  void Close() override {
    open_ = false;
    box_ = kEmptyBox;
    opt_boxes_.clear();
    other_box_ = kEmptyBox;
    submit_box_ = kEmptyBox;
    cancel_box_ = kEmptyBox;
  }

  ftxui::Element Render(ftxui::Element background,
                        int term_cols,
                        int /*term_rows*/) override {
    using namespace ftxui;
    const auto tr = [&](TextKey k) { return std::string(Tr(spec_.lang, k)); };
    const auto& pq = spec_.request;
    const int max_w = std::clamp(term_cols - 8, 38, 92);
    const int inner_w = std::max(16, max_w - 4);
    const int opt_count = static_cast<int>(pq.options.size());

    Elements rows;
    rows.push_back(text(""));
    rows.push_back(text("  " + tr(TextKey::QuestionTitle) + "  ") | bold |
                   color(Color::CyanLight));
    rows.push_back(
        text("  " + TruncateDisplayCols(pq.question, inner_w) + "  ") | bold);
    rows.push_back(text(""));

    opt_boxes_.assign(static_cast<size_t>(opt_count), kEmptyBox);
    for (int i = 0; i < opt_count; ++i) {
      const bool cur = (!typing_other_ && cursor_ == i);
      const bool checked = i < static_cast<int>(checked_.size()) &&
                           checked_[static_cast<size_t>(i)];
      std::string prefix = pq.multi_select ? (checked ? "[x] " : "[ ] ")
                                           : (cur ? "(●) " : "(○) ");
      std::string label =
          "  " + prefix + std::to_string(i + 1) + ". " +
          TruncateDisplayCols(pq.options[static_cast<size_t>(i)],
                              std::max(8, inner_w - 10)) +
          "  ";
      Element row_el = hbox({text(label), filler()});
      if (cur) {
        row_el = std::move(row_el) | bold | inverted;
      } else if (checked) {
        row_el = std::move(row_el) | color(Color::RGB(134, 239, 172));
      }
      rows.push_back(std::move(row_el) |
                     reflect(opt_boxes_[static_cast<size_t>(i)]));
    }

    {
      const bool on_other = typing_other_ || cursor_ == opt_count;
      const std::string other_val = other_ + (typing_other_ ? "▏" : "");
      const int other_budget = std::max(8, inner_w - 12);
      std::string shown_other = other_val;
      if (string_width(shown_other) > other_budget) {
        // Left-scroll tail so the live cursor stays visible while typing.
        std::vector<size_t> cp_starts;
        for (size_t i = 0; i < shown_other.size();) {
          cp_starts.push_back(i);
          const unsigned char b0 = static_cast<unsigned char>(shown_other[i]);
          size_t len = 1;
          if ((b0 & 0xE0) == 0xC0) len = 2;
          else if ((b0 & 0xF0) == 0xE0) len = 3;
          else if ((b0 & 0xF8) == 0xF0) len = 4;
          i = std::min(shown_other.size(), i + len);
        }
        size_t cut = 0;
        const int tail_budget = std::max(1, other_budget - 1);
        for (size_t k = 0; k < cp_starts.size(); ++k) {
          if (string_width(shown_other.substr(cp_starts[k])) <= tail_budget) {
            cut = cp_starts[k];
            break;
          }
        }
        shown_other = "…" + shown_other.substr(cut);
      }
      Element other_el = hbox(
          {text("  " + tr(TextKey::QuestionOtherLabel) + shown_other + "  "),
           filler()});
      if (typing_other_) {
        other_el = std::move(other_el) | bold |
                   bgcolor(Color::RGB(38, 46, 62)) | color(Color::White);
      } else if (on_other) {
        other_el = std::move(other_el) | bold | inverted;
      } else {
        other_el = std::move(other_el) | dim;
      }
      rows.push_back(std::move(other_el) | reflect(other_box_));
    }

    rows.push_back(text(""));
    Element submit_btn = text(" " + tr(TextKey::BtnSubmit) + " ") | bold |
                         color(Color::RGB(134, 239, 172));
    Element cancel_btn = text(" " + tr(TextKey::BtnCancel) + " ");
    rows.push_back(hbox({
        text("  "),
        std::move(submit_btn) | reflect(submit_box_),
        text("  "),
        std::move(cancel_btn) | reflect(cancel_box_),
        text("  "),
    }));
    rows.push_back(text("  " +
                        tr(pq.multi_select ? TextKey::QuestionHintMulti
                                           : TextKey::QuestionHintSingle) +
                        "  ") |
                   dim);
    rows.push_back(text(""));
    Element modal = vbox(std::move(rows)) | bgcolor(Color::RGB(22, 24, 30)) |
                    reflect(box_) | clear_under | center;
    return dbox({std::move(background), std::move(modal)});
  }

  bool OnEvent(ftxui::Event event) override {
    using namespace ftxui;
    if (event == Event::Custom) {
      return false;
    }
    const auto& pq = spec_.request;
    const int opt_count = static_cast<int>(pq.options.size());

    if (event.is_mouse()) {
      const auto& m = event.mouse();
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
        if (HitBox(submit_box_, m.x, m.y)) {
          Submit(false);
          return true;
        }
        if (HitBox(cancel_box_, m.x, m.y)) {
          Submit(true);
          return true;
        }
        if (HitBox(other_box_, m.x, m.y)) {
          cursor_ = opt_count;
          typing_other_ = true;
          return true;
        }
        for (int i = 0; i < static_cast<int>(opt_boxes_.size()); ++i) {
          if (HitBox(opt_boxes_[static_cast<size_t>(i)], m.x, m.y)) {
            cursor_ = i;
            typing_other_ = false;
            if (pq.multi_select && i < static_cast<int>(checked_.size())) {
              checked_[static_cast<size_t>(i)] =
                  !checked_[static_cast<size_t>(i)];
            } else if (!pq.multi_select) {
              Submit(false);
            }
            return true;
          }
        }
      }
      return true;
    }
    if (event == Event::CtrlG) {
      if (spec_.on_cancel_run) {
        spec_.on_cancel_run(pq.assistant_node_id);
      }
      return true;
    }
    if (typing_other_) {
      if (event == Event::Escape) {
        if (opt_count > 0) {
          typing_other_ = false;
        } else {
          Submit(true);
        }
        return true;
      }
      if (event == Event::Return) {
        Submit(false);
        return true;
      }
      if (event == Event::ArrowUp && opt_count > 0) {
        typing_other_ = false;
        cursor_ = opt_count - 1;
        return true;
      }
      if (event == Event::Backspace) {
        while (!other_.empty()) {
          const unsigned char b = static_cast<unsigned char>(other_.back());
          other_.pop_back();
          if ((b & 0xC0) != 0x80) break;
        }
        return true;
      }
      if (event.is_character()) {
        other_ += event.character();
        return true;
      }
      return true;
    }
    if (event == Event::Escape) {
      Submit(true);
      return true;
    }
    if (event == Event::ArrowUp || event == Event::Character('k')) {
      cursor_ = (cursor_ + opt_count) % (opt_count + 1);
      return true;
    }
    if (event == Event::ArrowDown || event == Event::Character('j') ||
        event == Event::Tab) {
      cursor_ = (cursor_ + 1) % (opt_count + 1);
      return true;
    }
    if (event == Event::Character(' ')) {
      if (cursor_ == opt_count) {
        typing_other_ = true;
      } else if (pq.multi_select && cursor_ >= 0 &&
                 cursor_ < static_cast<int>(checked_.size())) {
        checked_[static_cast<size_t>(cursor_)] =
            !checked_[static_cast<size_t>(cursor_)];
      }
      return true;
    }
    if (event == Event::Return) {
      if (cursor_ == opt_count && other_.empty()) {
        typing_other_ = true;
      } else {
        Submit(false);
      }
      return true;
    }
    if (event.is_character()) {
      const std::string& ch_str = event.character();
      if (ch_str.size() == 1) {
        const char ch = ch_str[0];
        if (ch >= '1' && ch <= '9') {
          const int idx = ch - '1';
          if (idx < opt_count) {
            cursor_ = idx;
            if (pq.multi_select && idx < static_cast<int>(checked_.size())) {
              checked_[static_cast<size_t>(idx)] =
                  !checked_[static_cast<size_t>(idx)];
            }
            return true;
          }
        }
      }
      if (cursor_ == opt_count && !ch_str.empty() &&
          static_cast<unsigned char>(ch_str[0]) >= 0x20) {
        typing_other_ = true;
        other_ += ch_str;
        return true;
      }
    }
    return true;
  }

 private:
  void Submit(bool cancelled) {
    const auto& pq = spec_.request;
    const int opt_count = static_cast<int>(pq.options.size());
    llm::QuestionAnswer ans;
    ans.cancelled = cancelled;
    if (!cancelled) {
      if (pq.multi_select) {
        for (int i = 0; i < opt_count; ++i) {
          if (i < static_cast<int>(checked_.size()) &&
              checked_[static_cast<size_t>(i)]) {
            ans.selected_options.push_back(pq.options[static_cast<size_t>(i)]);
          }
        }
        if (ans.selected_options.empty() && other_.empty() && !typing_other_ &&
            cursor_ >= 0 && cursor_ < opt_count) {
          ans.selected_options.push_back(
              pq.options[static_cast<size_t>(cursor_)]);
        }
      } else if (!typing_other_ && cursor_ >= 0 && cursor_ < opt_count) {
        ans.selected_options.push_back(
            pq.options[static_cast<size_t>(cursor_)]);
      }
      ans.custom_text = other_;
    }
    const uint64_t req_id = pq.id;
    auto cb = std::move(spec_.on_submit);
    Close();
    if (cb) {
      cb(req_id, std::move(ans));
    }
  }

  QuestionModalSpec spec_;
  bool open_ = true;
  int cursor_ = 0;
  std::vector<bool> checked_;
  std::string other_;
  bool typing_other_ = false;
  ftxui::Box box_ = kEmptyBox;
  std::vector<ftxui::Box> opt_boxes_;
  ftxui::Box other_box_ = kEmptyBox;
  ftxui::Box submit_box_ = kEmptyBox;
  ftxui::Box cancel_box_ = kEmptyBox;
};

}  // namespace

std::string BuildApprovalOrgSource(const llm::ApprovalRequest& ar, Lang lang) {
  const std::string tool = SanitizeSingleLine(ar.tool_name);
  std::string headline = "* TOOL " + (tool.empty() ? std::string("tool") : tool);
  if (const std::string sum = SanitizeSingleLine(ar.summary); !sum.empty()) {
    headline.push_back(' ');
    headline += TruncateDisplayCols(sum, 72);
  }

  const nlohmann::json args =
      ar.arguments_json.empty()
          ? nlohmann::json()
          : nlohmann::json::parse(ar.arguments_json, nullptr, false);
  const bool has_obj = args.is_object();

  std::string out = headline + "\n:PROPERTIES:\n";
  auto add_prop = [&](std::string_view key, std::string_view val) {
    const std::string clean = SanitizeSingleLine(val);
    if (clean.empty()) return;
    out.push_back(':');
    out.append(key);
    out += ": ";
    out += clean;
    out.push_back('\n');
  };
  add_prop("TOOL_NAME", tool);
  add_prop("CWD", ar.workspace_dir);
  add_prop("PATTERN", ar.suggested_pattern);
  if (has_obj) {
    if (args.contains("path") && args["path"].is_string()) {
      add_prop("PATH", args["path"].get_ref<const std::string&>());
    }
    if (args.contains("timeout_sec") && args["timeout_sec"].is_number_integer()) {
      add_prop("TIMEOUT_SEC",
               std::to_string(args["timeout_sec"].get<int64_t>()));
    }
    if (args.contains("background") && args["background"].is_boolean() &&
        args["background"].get<bool>()) {
      add_prop("BACKGROUND", "t");
    }
    if (args.contains("replace_all") && args["replace_all"].is_boolean() &&
        args["replace_all"].get<bool>()) {
      add_prop("REPLACE_ALL", "t");
    }
    if (args.contains("content") && args["content"].is_string()) {
      add_prop("BYTES",
               std::to_string(args["content"].get_ref<const std::string&>().size()));
    }
    if (args.contains("node_id") && args["node_id"].is_string()) {
      add_prop("NODE_ID", args["node_id"].get_ref<const std::string&>());
    }
    if (args.contains("keyword") && args["keyword"].is_string()) {
      add_prop("KEYWORD", args["keyword"].get_ref<const std::string&>());
    }
    if (args.contains("scheduled") && args["scheduled"].is_string()) {
      add_prop("SCHEDULED", args["scheduled"].get_ref<const std::string&>());
    }
    if (args.contains("deadline") && args["deadline"].is_string()) {
      add_prop("DEADLINE", args["deadline"].get_ref<const std::string&>());
    }
  }
  out += ":END:\n";

  bool wrote_primary = false;
  if (has_obj && (ar.tool_name == "run_command" || ar.tool_name == "read_secret") &&
      args.contains("command") && args["command"].is_string()) {
    AppendEscapedOrgBlock(out, "bash",
                          args["command"].get_ref<const std::string&>());
    wrote_primary = true;
  } else if (has_obj && ar.tool_name == "edit_file" &&
             ((args.contains("old_string") && args["old_string"].is_string()) ||
              (args.contains("new_string") && args["new_string"].is_string()))) {
    std::string diff_body;
    if (args.contains("old_string") && args["old_string"].is_string()) {
      diff_body += PrefixAllLines(args["old_string"].get_ref<const std::string&>(),
                                  "- ");
    }
    if (args.contains("new_string") && args["new_string"].is_string()) {
      if (!diff_body.empty()) diff_body.push_back('\n');
      diff_body += PrefixAllLines(args["new_string"].get_ref<const std::string&>(),
                                  "+ ");
    }
    AppendEscapedOrgBlock(out, "diff", diff_body);
    wrote_primary = true;
  } else if (has_obj && ar.tool_name == "write_file" &&
             args.contains("content") && args["content"].is_string()) {
    const std::string_view p =
        (args.contains("path") && args["path"].is_string())
            ? std::string_view(args["path"].get_ref<const std::string&>())
            : std::string_view(ar.summary);
    AppendEscapedOrgBlock(out, InferOrgSrcLang(p),
                          args["content"].get_ref<const std::string&>());
    wrote_primary = true;
  } else if (has_obj) {
    AppendEscapedOrgBlock(out, "json", args.dump(2));
    wrote_primary = true;
  } else if (!ar.arguments_json.empty()) {
    AppendEscapedOrgBlock(out, "", ar.arguments_json);
    wrote_primary = true;
  } else if (!ar.preview_lines.empty()) {
    std::string joined;
    for (size_t i = 0; i < ar.preview_lines.size(); ++i) {
      if (i > 0) joined.push_back('\n');
      joined += ar.preview_lines[i];
    }
    AppendEscapedOrgBlock(out, "", joined);
    wrote_primary = true;
  }

  if (wrote_primary && has_obj &&
      (ar.tool_name == "run_command" || ar.tool_name == "read_secret" ||
       ar.tool_name == "edit_file" || ar.tool_name == "write_file")) {
    out += "** ";
    out += std::string(Tr(lang, TextKey::ApprovalArgsHeading));
    out.push_back('\n');
    AppendEscapedOrgBlock(out, "json", args.dump(2));
  }
  return out;
}

std::unique_ptr<IModal> MakeApprovalModal(ApprovalModalSpec spec) {
  return std::make_unique<ApprovalModal>(std::move(spec));
}

std::unique_ptr<IModal> MakeQuestionModal(QuestionModalSpec spec) {
  return std::make_unique<QuestionModal>(std::move(spec));
}

}  // namespace orgness::ui
