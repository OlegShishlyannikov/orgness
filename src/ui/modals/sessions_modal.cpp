#include "ui/modals/sessions_modal.hpp"

#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/component/mouse.hpp"
#include "ftxui-kitty/screen/box.hpp"
#include "org/parser.hpp"
#include "ui/ftxui_factories.hpp"
#include "ui/platform_io.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <unordered_set>
#include <utility>
#include <vector>

namespace orgness::ui {

namespace {

constexpr int kSessionsVisibleRows = 12;

class SessionsModal final : public IModal {
 public:
  explicit SessionsModal(SessionsModalSpec spec) : spec_(std::move(spec)) {}

  std::string_view Id() const noexcept override { return "sessions"; }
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
                        int term_cols,
                        int /*term_rows*/) override {
    using namespace ftxui;
    const int max_w = std::clamp(term_cols - 8, 46, 98);
    const int inner_w = std::max(20, max_w - 4);

    const std::vector<std::string> tabs = {
        std::string(Tr(spec_.lang, TextKey::SessionsTabRecent)),
        std::string(Tr(spec_.lang, TextKey::SessionsTabTemplates)),
        std::string(Tr(spec_.lang, TextKey::SessionsTabSearch)),
    };

    const TextKey qlabel =
        (tab_ == 0)
            ? TextKey::SessionsFilterLabel
            : ((tab_ == 1) ? TextKey::SessionsNewTitleLabel
                           : TextKey::SessionsSearchLabel);

    std::vector<SelectableRow> list_rows;
    if (tab_ == 0) {
      const auto items = FilteredSessions();
      list_rows.reserve(items.size());
      for (const auto* e : items) {
        list_rows.push_back(SelectableRow{
            .label = TruncateDisplayCols(e->title, 28),
            .right_badge = TruncateDisplayCols(e->path.filename().string(),
                                               std::max(12, inner_w - 34)),
            .active_bg = Color::CyanLight,
        });
      }
    } else if (tab_ == 1) {
      list_rows.reserve(spec_.templates.size());
      for (const auto& t : spec_.templates) {
        std::string lbl = t.name;
        if (!t.description.empty()) {
          lbl += " — " +
                 TruncateDisplayCols(t.description, std::max(12, inner_w - 20));
        }
        list_rows.push_back(SelectableRow{
            .label = std::move(lbl),
            .active_bg = Color::CyanLight,
        });
      }
    } else {
      list_rows.reserve(hits_.size());
      for (const auto& h : hits_) {
        list_rows.push_back(SelectableRow{
            .label = "[" + TruncateDisplayCols(h.file_title, 18) + "] " +
                     TruncateDisplayCols(h.snippet, std::max(16, inner_w - 26)),
            .active_bg = Color::CyanLight,
        });
      }
    }

    const int n = static_cast<int>(list_rows.size());
    choice_ = (n > 0) ? std::clamp(choice_, 0, n - 1) : 0;
    last_scroll_start_ = std::max(0, choice_ - kSessionsVisibleRows + 1);

    Elements body;
    body.push_back(MakeTabBar(tabs, tab_, &tab_boxes_, Color::CyanLight));
    body.push_back(
        hbox({text(std::string(Tr(spec_.lang, qlabel))) | dim,
              text(TruncateDisplayCols(query_, std::max(10, inner_w - 14)) +
                   "▏") |
                  bold | color(Color::White),
              filler()}) |
        bgcolor(Color::RGB(34, 40, 52)));
    body.push_back(text(""));
    body.push_back(
        MakeSelectableList(
            list_rows,
            SelectableListOptions{
                .visible_rows = kSessionsVisibleRows,
                .scroll_offset = last_scroll_start_,
                .selected_index = choice_,
                .empty_text = std::string(Tr(spec_.lang, TextKey::SessionsEmpty)),
            },
            &row_boxes_) |
        size(WIDTH, GREATER_THAN, inner_w));

    return ModalFrameBuilder()
        .Title(std::string(Tr(spec_.lang, TextKey::SessionsTitle)))
        .Hint(std::string(Tr(spec_.lang, TextKey::SessionsHint)))
        .Accent(Color::White)
        .Background(Color::RGB(22, 24, 30))
        .MaxWidth(max_w)
        .ReflectBox(&box_)
        .Overlay(std::move(background), vbox(std::move(body)));
  }

  bool OnEvent(ftxui::Event event) override {
    using namespace ftxui;
    if (event == Event::Custom) {
      return false;
    }
    const int cur_count = CurrentCount();
    if (event.is_mouse()) {
      const auto& m = event.mouse();
      if (m.button == Mouse::WheelUp && cur_count > 0) {
        choice_ = std::max(0, choice_ - 3);
        return true;
      }
      if (m.button == Mouse::WheelDown && cur_count > 0) {
        choice_ = std::min(cur_count - 1, choice_ + 3);
        return true;
      }
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
        for (int t = 0; t < static_cast<int>(tab_boxes_.size()); ++t) {
          if (HitBox(tab_boxes_[static_cast<size_t>(t)], m.x, m.y)) {
            tab_ = t;
            choice_ = 0;
            if (tab_ == 2) RefreshSearch();
            return true;
          }
        }
        if (HasRenderedBox(box_) && !box_.Contain(m.x, m.y)) {
          Close();
          return true;
        }
        for (int i = 0; i < static_cast<int>(row_boxes_.size()); ++i) {
          if (HitBox(row_boxes_[static_cast<size_t>(i)], m.x, m.y)) {
            choice_ = last_scroll_start_ + i;
            ActivateChoice();
            return true;
          }
        }
      }
      return true;
    }
    if (event == Event::Escape || IsAltLetter(event, 'h')) {
      Close();
      return true;
    }
    if (event == Event::Tab || event == Event::ArrowRight) {
      tab_ = (tab_ + 1) % 3;
      choice_ = 0;
      if (tab_ == 2) RefreshSearch();
      return true;
    }
    if (event == Event::TabReverse || event == Event::ArrowLeft) {
      tab_ = (tab_ + 2) % 3;
      choice_ = 0;
      if (tab_ == 2) RefreshSearch();
      return true;
    }
    if (event == Event::ArrowUp) {
      if (cur_count > 0) choice_ = (choice_ + cur_count - 1) % cur_count;
      return true;
    }
    if (event == Event::ArrowDown) {
      if (cur_count > 0) choice_ = (choice_ + 1) % cur_count;
      return true;
    }
    if (event == Event::Return) {
      ActivateChoice();
      return true;
    }
    if (event == Event::Backspace) {
      while (!query_.empty()) {
        const unsigned char b = static_cast<unsigned char>(query_.back());
        query_.pop_back();
        if ((b & 0xC0) != 0x80) break;
      }
      choice_ = 0;
      if (tab_ == 2) RefreshSearch();
      return true;
    }
    if (event.is_character()) {
      query_ += event.character();
      choice_ = 0;
      if (tab_ == 2) RefreshSearch();
      return true;
    }
    return true;
  }

 private:
  std::vector<const RecentSessionEntry*> FilteredSessions() const {
    std::vector<const RecentSessionEntry*> out;
    const std::string qlow = util::FoldCaseUtf8(query_);
    for (const auto& s : spec_.sessions) {
      if (qlow.empty()) {
        out.push_back(&s);
        continue;
      }
      const std::string hay =
          util::FoldCaseUtf8(s.title + " " + s.path.string() + " " + s.cwd);
      if (hay.find(qlow) != std::string::npos) {
        out.push_back(&s);
      }
    }
    return out;
  }

  int CurrentCount() const {
    if (tab_ == 0) return static_cast<int>(FilteredSessions().size());
    if (tab_ == 1) return static_cast<int>(spec_.templates.size());
    return static_cast<int>(hits_.size());
  }

  void EnsureSearchIndex() {
    if (search_index_loaded_) {
      return;
    }
    search_index_loaded_ = true;
    std::vector<std::filesystem::path> files;
    files.reserve(spec_.sessions.size() + 1);
    if (!spec_.current_file.empty()) {
      files.push_back(spec_.current_file);
    }
    for (const auto& s : spec_.sessions) {
      files.push_back(s.path);
    }
    std::unordered_set<std::string> seen_files;
    for (const auto& p : files) {
      std::error_code ec;
      const auto canon = std::filesystem::weakly_canonical(p, ec);
      const std::string key = (ec ? p.lexically_normal() : canon).string();
      if (!seen_files.insert(key).second) {
        continue;
      }
      const auto parsed = org::ParseOrgFile(p);
      if (!parsed.document.has_value()) {
        continue;
      }
      const auto& doc = *parsed.document;
      const std::string file_title =
          std::string(doc.GetFileKeyword("TITLE").value_or(p.stem().string()));
      std::vector<std::string> stack;
      for (auto it = doc.root_ids.rbegin(); it != doc.root_ids.rend(); ++it) {
        stack.push_back(*it);
      }
      std::unordered_set<std::string> seen_nodes;
      while (!stack.empty()) {
        const std::string nid = std::move(stack.back());
        stack.pop_back();
        if (!seen_nodes.insert(nid).second) continue;
        const org::OrgNode* n = doc.Find(nid);
        if (!n) continue;
        for (auto it = n->children.rbegin(); it != n->children.rend(); ++it) {
          stack.push_back(*it);
        }
        IndexedNode entry;
        entry.file_path = p;
        entry.file_title = file_title;
        entry.node_id = n->id;
        entry.title = n->title.empty() ? std::string(org::NodeKindLabel(n->kind))
                                       : n->title;
        entry.body = n->body;
        entry.folded_title = util::FoldCaseUtf8(n->title);
        entry.folded_body = util::FoldCaseUtf8(n->body);
        search_index_.push_back(std::move(entry));
      }
    }
  }

  static std::string MakeMatchSnippet(std::string_view text, size_t match_pos) {
    size_t start = (match_pos > 30) ? (match_pos - 30) : 0;
    while (start > 0 &&
           (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) {
      --start;
    }
    std::string out;
    out.reserve(96);
    if (start > 0) out += "…";
    for (size_t i = start; i < text.size() && out.size() < 90; ++i) {
      const char c = text[i];
      out.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
    }
    return out;
  }

  void RefreshSearch() {
    hits_.clear();
    if (tab_ != 2 || query_.empty()) {
      return;
    }
    const std::string needle = util::FoldCaseUtf8(query_);
    if (needle.empty()) {
      return;
    }
    EnsureSearchIndex();
    constexpr size_t kMaxHits = 40;
    for (const auto& entry : search_index_) {
      if (hits_.size() >= kMaxHits) {
        break;
      }
      if (const size_t tpos = entry.folded_title.find(needle);
          tpos != std::string::npos) {
        hits_.push_back(CrossSessionHit{
            entry.file_path, entry.file_title, entry.node_id, entry.title,
            MakeMatchSnippet(entry.title, std::min(tpos, entry.title.size()))});
        continue;
      }
      if (const size_t bpos = entry.folded_body.find(needle);
          bpos != std::string::npos) {
        hits_.push_back(CrossSessionHit{
            entry.file_path, entry.file_title, entry.node_id, entry.title,
            MakeMatchSnippet(entry.body, std::min(bpos, entry.body.size()))});
      }
    }
  }

  void ActivateChoice() {
    if (tab_ == 0) {
      const auto items = FilteredSessions();
      if (choice_ >= 0 && choice_ < static_cast<int>(items.size())) {
        const auto target_path = items[static_cast<size_t>(choice_)]->path;
        auto cb = std::move(spec_.on_open_session);
        Close();
        if (cb) cb(target_path, {});
      }
      return;
    }
    if (tab_ == 1) {
      if (choice_ >= 0 && choice_ < static_cast<int>(spec_.templates.size())) {
        if (spec_.can_switch && !spec_.can_switch()) {
          auto err_cb = std::move(spec_.on_error);
          Close();
          if (err_cb) err_cb(std::string(Tr(spec_.lang, TextKey::NoteCancelRunningLlm)));
          return;
        }
        const auto tpl = spec_.templates[static_cast<size_t>(choice_)];
        std::filesystem::path dest =
            spec_.sessions_dir.empty() ? spec_.fallback_dir : spec_.sessions_dir;
        std::filesystem::path created_path;
        std::string err;
        if (CreateSessionFromTemplate(tpl, dest, query_,
                                      spec_.effective_cwd.string(),
                                      spec_.default_profile, created_path,
                                      &err)) {
          auto cb = std::move(spec_.on_open_session);
          Close();
          if (cb) cb(created_path, {});
        } else {
          auto err_cb = std::move(spec_.on_error);
          Close();
          if (err_cb) err_cb(TruncateDisplayCols(err, 80));
        }
      }
      return;
    }
    if (choice_ >= 0 && choice_ < static_cast<int>(hits_.size())) {
      const auto hit = hits_[static_cast<size_t>(choice_)];
      auto cb = std::move(spec_.on_open_session);
      Close();
      if (cb) cb(hit.file_path, hit.node_id);
    }
  }

  struct IndexedNode {
    std::filesystem::path file_path;
    std::string file_title;
    std::string node_id;
    std::string title;
    std::string body;
    std::string folded_title;
    std::string folded_body;
  };

  SessionsModalSpec spec_;
  bool open_ = true;
  int tab_ = 0;
  int choice_ = 0;
  int last_scroll_start_ = 0;
  std::string query_;
  bool search_index_loaded_ = false;
  std::vector<IndexedNode> search_index_;
  std::vector<CrossSessionHit> hits_;
  ftxui::Box box_ = kEmptyBox;
  std::vector<ftxui::Box> tab_boxes_;
  std::vector<ftxui::Box> row_boxes_;
};

}  // namespace

std::unique_ptr<IModal> MakeSessionsModal(SessionsModalSpec spec) {
  return std::make_unique<SessionsModal>(std::move(spec));
}

}  // namespace orgness::ui
