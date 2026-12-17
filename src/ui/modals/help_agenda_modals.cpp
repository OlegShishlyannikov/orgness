#include "ui/modals/help_agenda_modals.hpp"

#include "ftxui-kitty/component/component.hpp"
#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/component/mouse.hpp"
#include "ftxui-kitty/screen/box.hpp"
#include "ftxui-org/org_view.hpp"
#include "llm/config.hpp"
#include "org/dialogue.hpp"
#include "org/parser.hpp"
#include "org/schedule.hpp"
#include "ui/ftxui_factories.hpp"
#include "ui/platform_io.hpp"

#include <algorithm>
#include <format>
#include <ranges>
#include <unordered_set>
#include <utility>
#include <vector>

namespace orgness::ui {

namespace {

std::pair<int, int> ComputeOrgModalDims(int term_cols, int term_rows) {
  const int modal_w = std::clamp(term_cols - 6, 20, 108);
  const int modal_h = std::max(5, term_rows - 4);
  return {modal_w, modal_h};
}

class HelpModal final : public IModal {
 public:
  explicit HelpModal(Lang lang) {
    doc_ = org::ParseOrg(BuildHelpOrgSource(lang));
    view_.SetInlineMediaEnabled(false);
    view_.SetSource(doc_.raw_source, /*apply_default_folds=*/true);
    const auto& hl = view_.Snapshot().headline_lines;
    view_.SetReadonlyHeadlineLines(
        std::unordered_set<int>(hl.begin(), hl.end()));
    view_.JumpTop();

    ftxui_org::OrgViewCallbacks cbs;
    cbs.on_follow_link = [this](const ftxui_org::LinkSpan& link) {
      FollowLink(link);
    };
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

  std::string_view Id() const noexcept override { return "help"; }
  ModalFlags Flags() const noexcept override {
    return ModalFlags::PausesMedia | ModalFlags::BlocksCaretBlink;
  }
  bool IsOpen() const noexcept override { return open_; }

  void Close() override {
    open_ = false;
    view_.ClearHoveredLink();
    view_.ClearViewSelection();
    box_ = kEmptyBox;
  }

  ftxui::Element Render(ftxui::Element background,
                        int term_cols,
                        int term_rows) override {
    using namespace ftxui;
    last_cols_ = term_cols;
    last_rows_ = term_rows;
    const auto [modal_w, modal_h] = ComputeOrgModalDims(term_cols, term_rows);
    const int hw = ContentWidth();
    const int hh = PaneRows();
    const int total_rows = view_.TotalVisualRows(hw);
    Element body = hbox({
        text("  "),
        comp_->Render() | size(WIDTH, EQUAL, hw) | size(HEIGHT, EQUAL, hh),
        text(" "),
        MakeScrollbar(total_rows, hh, view_.ScrollY(), false),
        text(" "),
    });
    Element modal = vbox({text(""), std::move(body), text("")}) |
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
    if (event.is_mouse()) {
      if (view_.IsViewSelecting()) {
        comp_->OnEvent(std::move(event));
        return true;
      }
      const auto& m = event.mouse();
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed &&
          HasRenderedBox(box_) && !box_.Contain(m.x, m.y)) {
        Close();
        return true;
      }
      comp_->OnEvent(std::move(event));
      return true;
    }
    if (event == Event::Escape && view_.IsViewSelecting()) {
      comp_->OnEvent(std::move(event));
      return true;
    }
    if (event == Event::Escape || event == Event::Character('?') ||
        event == Event::Character('q') || event == Event::F1) {
      Close();
      return true;
    }
    const int hw = ContentWidth();
    const int hh = PaneRows();
    const int page = std::max(1, hh - 2);
    if (event == Event::PageUp) {
      view_.PageMove(-page, hw, hh);
      return true;
    }
    if (event == Event::PageDown) {
      view_.PageMove(page, hw, hh);
      return true;
    }
    if (event == Event::Home) {
      view_.JumpTop();
      return true;
    }
    if (event == Event::End) {
      view_.JumpBottom(hw, hh);
      return true;
    }
    if (event == Event::CtrlO) {
      PopJump();
      return true;
    }
    if (event == Event::ArrowLeft) {
      if (view_.CycleLinkAtCursor(-1, hw, hh)) {
        return true;
      }
      const int cur_line = view_.CursorSourceLine();
      if (!view_.IsLineFolded(cur_line) && view_.ToggleFoldAtLine(cur_line)) {
        return true;
      }
      const auto& snap = view_.Snapshot();
      if (cur_line >= 0 && cur_line < snap.LineCount()) {
        const uint32_t cur_byte =
            snap.line_starts[static_cast<size_t>(cur_line)];
        if (const org::OrgNode* hn = FindNodeAt(cur_byte)) {
          const int head_line =
              view_.LineForByte(static_cast<uint32_t>(hn->own_start_byte));
          if (cur_line > head_line) {
            view_.RevealAndJumpToByte(
                static_cast<uint32_t>(hn->own_start_byte), hw, hh);
          } else if (!hn->parent_id.empty()) {
            if (const org::OrgNode* hp = doc_.Find(hn->parent_id)) {
              view_.RevealAndJumpToByte(
                  static_cast<uint32_t>(hp->own_start_byte), hw, hh);
            }
          }
        }
      }
      return true;
    }
    if (event == Event::ArrowRight) {
      if (view_.CycleLinkAtCursor(1, hw, hh)) {
        return true;
      }
      const int cur_line = view_.CursorSourceLine();
      if (view_.IsLineFolded(cur_line) && view_.ToggleFoldAtLine(cur_line)) {
        return true;
      }
      const auto& snap = view_.Snapshot();
      if (cur_line >= 0 && cur_line < snap.LineCount()) {
        const uint32_t cur_byte =
            snap.line_starts[static_cast<size_t>(cur_line)];
        if (const org::OrgNode* hn = FindNodeAt(cur_byte);
            hn && !hn->children.empty()) {
          if (const org::OrgNode* hc = doc_.Find(hn->children.front())) {
            view_.RevealAndJumpToByte(
                static_cast<uint32_t>(hc->own_start_byte), hw, hh);
          }
        }
      }
      return true;
    }
    comp_->OnEvent(std::move(event));
    return true;
  }

 private:
  struct JumpEntry {
    int line = 0;
    int scroll_y = 0;
    std::string footnote_name;
  };

  int ContentWidth() const {
    return std::max(1, ComputeOrgModalDims(last_cols_, last_rows_).first - 5);
  }
  int PaneRows() const {
    return std::max(1, ComputeOrgModalDims(last_cols_, last_rows_).second - 2);
  }

  const org::OrgNode* FindNodeAt(uint32_t byte_off) const {
    const org::OrgNode* best = nullptr;
    size_t best_start = 0;
    for (const auto& [nid, node] : doc_.nodes) {
      if (byte_off >= node.own_start_byte && byte_off < node.own_end_byte) {
        if (!best || node.own_start_byte >= best_start) {
          best = &node;
          best_start = node.own_start_byte;
        }
      }
    }
    return best;
  }

  void PushJump(std::string fn_name = {}) {
    if (jump_stack_.size() >= 64) {
      jump_stack_.erase(jump_stack_.begin());
    }
    jump_stack_.push_back(
        {view_.CursorSourceLine(), view_.ScrollY(), std::move(fn_name)});
  }

  void PopJump() {
    if (jump_stack_.empty()) {
      return;
    }
    const JumpEntry entry = std::move(jump_stack_.back());
    jump_stack_.pop_back();
    const auto& snap = view_.Snapshot();
    if (snap.LineCount() <= 0) {
      return;
    }
    const int clamped = std::clamp(entry.line, 0, snap.LineCount() - 1);
    const int hw = ContentWidth();
    const int hh = PaneRows();
    view_.RevealAndJumpToByte(snap.line_starts[static_cast<size_t>(clamped)],
                              hw, hh);
    view_.SetScrollY(entry.scroll_y, hw, hh);
  }

  void FollowLink(const ftxui_org::LinkSpan& link) {
    const int hw = ContentWidth();
    const int hh = PaneRows();
    const auto& snap = view_.Snapshot();
    if (link.kind == ftxui_org::LinkKind::Heading) {
      const std::string target_id =
          org::FindHeadingByLinkTarget(doc_, link.target);
      if (const org::OrgNode* node = doc_.Find(target_id)) {
        PushJump();
        view_.RevealAndJumpToByte(static_cast<uint32_t>(node->own_start_byte),
                                  hw, hh);
        view_.SetScrollY(view_.CursorVisualRow(), hw, hh);
      }
      return;
    }
    if (link.kind == ftxui_org::LinkKind::FootnoteRef) {
      for (const auto& cand : snap.links) {
        if (cand.kind == ftxui_org::LinkKind::FootnoteDef &&
            cand.target == link.target) {
          PushJump(link.target);
          view_.RevealAndJumpToByte(cand.start_byte, hw, hh);
          return;
        }
      }
      return;
    }
    if (link.kind == ftxui_org::LinkKind::FootnoteDef) {
      if (!jump_stack_.empty() &&
          jump_stack_.back().footnote_name == link.target) {
        PopJump();
        return;
      }
      for (const auto& cand : snap.links) {
        if (cand.kind == ftxui_org::LinkKind::FootnoteRef &&
            cand.target == link.target) {
          PushJump();
          view_.RevealAndJumpToByte(cand.start_byte, hw, hh);
          return;
        }
      }
    }
  }

  bool open_ = true;
  int last_cols_ = 80;
  int last_rows_ = 24;
  org::OrgDocument doc_;
  ftxui_org::OrgViewModel view_;
  ftxui::Component comp_;
  std::vector<JumpEntry> jump_stack_;
  ftxui::Box box_ = kEmptyBox;
};

class AgendaModal final : public IModal {
 public:
  AgendaModal(std::string source,
              std::function<void(const std::string&)> on_jump)
      : on_jump_(std::move(on_jump)) {
    view_.SetInlineMediaEnabled(false);
    view_.SetSource(source, /*apply_default_folds=*/false);
    const auto& al = view_.Snapshot().headline_lines;
    view_.SetReadonlyHeadlineLines(
        std::unordered_set<int>(al.begin(), al.end()));
    view_.JumpTop();

    ftxui_org::OrgViewCallbacks cbs;
    cbs.on_follow_link = [this](const ftxui_org::LinkSpan& link) {
      if (!link.target.starts_with("id:")) {
        return;
      }
      const std::string target_id = link.target.substr(3);
      auto cb = std::move(on_jump_);
      Close();
      if (cb) {
        cb(target_id);
      }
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

  std::string_view Id() const noexcept override { return "agenda"; }
  ModalFlags Flags() const noexcept override {
    return ModalFlags::PausesMedia | ModalFlags::BlocksCaretBlink;
  }
  bool IsOpen() const noexcept override { return open_; }

  void Close() override {
    open_ = false;
    view_.ClearHoveredLink();
    view_.ClearViewSelection();
    box_ = kEmptyBox;
  }

  ftxui::Element Render(ftxui::Element background,
                        int term_cols,
                        int term_rows) override {
    using namespace ftxui;
    last_cols_ = term_cols;
    last_rows_ = term_rows;
    const auto [modal_w, modal_h] = ComputeOrgModalDims(term_cols, term_rows);
    const int aw = ContentWidth();
    const int ah = PaneRows();
    const int total_rows = view_.TotalVisualRows(aw);
    Element body = hbox({
        text("  "),
        comp_->Render() | size(WIDTH, EQUAL, aw) | size(HEIGHT, EQUAL, ah),
        text(" "),
        MakeScrollbar(total_rows, ah, view_.ScrollY(), false),
        text(" "),
    });
    Element modal = vbox({text(""), std::move(body), text("")}) |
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
    if (event.is_mouse()) {
      if (view_.IsViewSelecting()) {
        comp_->OnEvent(std::move(event));
        return true;
      }
      const auto& m = event.mouse();
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed &&
          HasRenderedBox(box_) && !box_.Contain(m.x, m.y)) {
        Close();
        return true;
      }
      comp_->OnEvent(std::move(event));
      return true;
    }
    if (event == Event::Escape || event == Event::Character('q') ||
        IsAltLetter(event, 'o')) {
      Close();
      return true;
    }
    const int aw = ContentWidth();
    const int ah = PaneRows();
    const int page = std::max(1, ah - 2);
    if (event == Event::PageUp) {
      view_.PageMove(-page, aw, ah);
      return true;
    }
    if (event == Event::PageDown) {
      view_.PageMove(page, aw, ah);
      return true;
    }
    if (event == Event::Home) {
      view_.JumpTop();
      return true;
    }
    if (event == Event::End) {
      view_.JumpBottom(aw, ah);
      return true;
    }
    comp_->OnEvent(std::move(event));
    return true;
  }

 private:
  int ContentWidth() const {
    return std::max(1, ComputeOrgModalDims(last_cols_, last_rows_).first - 5);
  }
  int PaneRows() const {
    return std::max(1, ComputeOrgModalDims(last_cols_, last_rows_).second - 2);
  }

  bool open_ = true;
  int last_cols_ = 80;
  int last_rows_ = 24;
  std::function<void(const std::string&)> on_jump_;
  ftxui_org::OrgViewModel view_;
  ftxui::Component comp_;
  ftxui::Box box_ = kEmptyBox;
};

}  // namespace

std::string BuildAgendaOrgSource(const org::OrgDocument& doc,
                                 std::chrono::system_clock::time_point now,
                                 Lang lang,
                                 const llm::GlobalConfig* global_cfg) {
  struct Entry {
    std::chrono::system_clock::time_point tp;
    std::string id;
    std::string title;
    org::OrgTimestamp ts;
    org::NodeKind kind = org::NodeKind::Raw;
    llm::ToolApprovalMode tools_mode = llm::ToolApprovalMode::Ask;
  };
  std::vector<Entry> scheduled;
  std::vector<Entry> deadlines;

  org::TraversePreOrder(doc, [&](const org::OrgNode& n) {
    const org::NodePlanning plan = org::ExtractNodePlanning(doc, n);
    const bool closed_kw = org::IsNodeClosedHeading(doc, n);
    if (plan.scheduled && plan.scheduled->active && !closed_kw) {
      Entry e{plan.scheduled->time_point, n.id, n.title, *plan.scheduled,
              n.kind, llm::ToolApprovalMode::Ask};
      if (n.kind == org::NodeKind::User || n.kind == org::NodeKind::Merge) {
        if (const auto cfg = llm::ResolveConfig(doc, n.id, global_cfg);
            cfg.Ok()) {
          e.tools_mode = cfg.config.schedule_tools;
        }
      }
      scheduled.push_back(std::move(e));
    }
    if (plan.deadline && plan.deadline->active && !closed_kw) {
      deadlines.push_back({plan.deadline->time_point, n.id, n.title,
                           *plan.deadline, n.kind,
                           llm::ToolApprovalMode::Ask});
    }
  });

  std::ranges::stable_sort(scheduled, {}, &Entry::tp);
  std::ranges::stable_sort(deadlines, {}, &Entry::tp);

  auto format_date_code = [](const org::OrgTimestamp& ts) {
    if (ts.has_time) {
      return std::format("{:04d}-{:02d}-{:02d} {:02d}:{:02d}", ts.year,
                         ts.month, ts.day, ts.hour, ts.minute);
    }
    return std::format("{:04d}-{:02d}-{:02d}", ts.year, ts.month, ts.day);
  };

  const std::string_view untitled = Tr(lang, TextKey::AgendaUntitled);
  std::string out = "* " +
                    std::string(Tr(lang, TextKey::AgendaScheduledHeading)) +
                    " (" + std::to_string(scheduled.size()) + ")\n";
  if (scheduled.empty()) {
    out += std::string(Tr(lang, TextKey::AgendaScheduledEmpty)) + "\n";
  } else {
    for (const auto& e : scheduled) {
      const auto delta =
          std::chrono::duration_cast<std::chrono::seconds>(e.tp - now);
      out += "- ~" + format_date_code(e.ts) + "~";
      if (e.ts.repeater.Valid()) {
        out += " (" + FormatRepeaterSuffix(e.ts.repeater) + ")";
      }
      out += " · " + FormatRelativeDurationLocalized(lang, delta);
      out += " · [[id:" + e.id + "][" +
             SanitizeOrgLinkLabel(e.title, untitled) + "]]";
      if (e.kind == org::NodeKind::User || e.kind == org::NodeKind::Merge) {
        if (e.tools_mode == llm::ToolApprovalMode::Readonly) {
          out += " · ~readonly~";
        } else if (e.tools_mode == llm::ToolApprovalMode::Auto) {
          out += " · ~auto~";
        }
      } else {
        out += " · (" + std::string(Tr(lang, TextKey::AgendaNoteSuffix)) + ")";
      }
      out.push_back('\n');
    }
  }
  out += "\n* " + std::string(Tr(lang, TextKey::AgendaDeadlinesHeading)) +
         " (" + std::to_string(deadlines.size()) + ")\n";
  if (deadlines.empty()) {
    out += std::string(Tr(lang, TextKey::AgendaDeadlinesEmpty)) + "\n";
  } else {
    for (const auto& e : deadlines) {
      const auto delta =
          std::chrono::duration_cast<std::chrono::seconds>(e.tp - now);
      out += "- ~" + format_date_code(e.ts) + "~ · " +
             FormatRelativeDurationLocalized(lang, delta) + " · [[id:" + e.id +
             "][" + SanitizeOrgLinkLabel(e.title, untitled) + "]]\n";
    }
  }
  return out;
}

std::unique_ptr<IModal> MakeHelpModal(Lang lang) {
  return std::make_unique<HelpModal>(lang);
}

std::unique_ptr<IModal> MakeAgendaModal(
    std::string agenda_org_source,
    std::function<void(const std::string& target_node_id)> on_jump_to_node) {
  return std::make_unique<AgendaModal>(std::move(agenda_org_source),
                                       std::move(on_jump_to_node));
}

}  // namespace orgness::ui
