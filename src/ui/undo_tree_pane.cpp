#include "ui/undo_tree_pane.hpp"

#include "ftxui-kitty/component/mouse.hpp"
#include "ftxui-kitty/screen/box.hpp"
#include "ftxui-kitty/screen/color.hpp"
#include "ftxui-kitty/screen/string.hpp"
#include "ui/ftxui_factories.hpp"
#include "ui/platform_io.hpp"
#include "util/diff.hpp"

#include <algorithm>
#include <ctime>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

namespace orgness::ui {

namespace {

enum class MiniMode : uint8_t {
  None,
  StoreRegister,
  JumpRegister,
};

struct GraphRailSeg {
  std::string glyph;
  bool active = false;
};

struct GraphRow {
  bool is_connector = false;
  org::UndoNodeId node_id = org::kInvalidUndoNodeId;
  std::vector<GraphRailSeg> prefix_rails;
  int node_lane = 0;
  bool on_active_path = false;
  bool is_current = false;
  bool is_saved = false;
};

std::string EditKindShortLabel(Lang lang, org::EditKind kind) {
  const bool ru = (lang == Lang::Ru);
  switch (kind) {
    case org::EditKind::Initial:
      return ru ? "старт" : "init";
    case org::EditKind::InlineEdit:
      return ru ? "правка" : "edit";
    case org::EditKind::ExternalEditor:
      return "$EDITOR";
    case org::EditKind::DeleteSubtree:
      return ru ? "удал." : "del";
    case org::EditKind::MoveSubtree:
      return ru ? "перем." : "move";
    case org::EditKind::PromoteDemote:
      return ru ? "уров." : "level";
    case org::EditKind::TodoCycle:
      return "TODO";
    case org::EditKind::TagToggle:
      return ru ? "тег" : "tag";
    case org::EditKind::ScheduleEdit:
      return ru ? "план" : "sched";
    case org::EditKind::PropertyEdit:
      return ru ? "св-во" : "prop";
    case org::EditKind::Rename:
      return ru ? "имя" : "rename";
    case org::EditKind::Checkbox:
      return ru ? "чек" : "check";
    case org::EditKind::Merge:
      return ru ? "слиян." : "merge";
    case org::EditKind::Attach:
      return ru ? "файл" : "attach";
    case org::EditKind::BabelRun:
      return "babel";
    case org::EditKind::LlmTurn:
      return "LLM";
    case org::EditKind::LlmError:
      return ru ? "LLM ош." : "LLM err";
    case org::EditKind::OrgTool:
      return ru ? "тул" : "tool";
    case org::EditKind::ExternalDisk:
      return ru ? "диск" : "ext";
    case org::EditKind::Other:
      return ru ? "правка" : "edit";
  }
  return "edit";
}

std::string FormatLocalTimeHms(int64_t unix_sec) {
  if (unix_sec <= 0) {
    return "--:--:--";
  }
  const std::time_t tt = static_cast<std::time_t>(unix_sec);
  std::tm tm{};
  ::localtime_r(&tt, &tm);
  char buf[16];
  if (std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm) == 0) {
    return "--:--:--";
  }
  return std::string(buf);
}

std::vector<std::string> SplitLinesCopy(std::string_view text) {
  std::vector<std::string> lines;
  if (text.empty()) {
    return lines;
  }
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) {
      lines.emplace_back(text.substr(pos));
      break;
    }
    lines.emplace_back(text.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return lines;
}

}  // namespace

struct UndoTreePane::Impl {
  UndoTreePaneHost host;
  bool open = false;
  bool restore_edit_mode = false;

  // Session-persistent preferences.
  bool diff_open = false;
  UndoDiffMode diff_mode = UndoDiffMode::VsParent;
  bool show_timestamps = false;

  // Rollback state captured on Open().
  org::DocSnapshot entry_snapshot;
  org::UndoNavigationState entry_nav_state;
  org::UndoNodeId entry_node_id = org::kInvalidUndoNodeId;

  // Interactive mini-mode (m / r registers).
  MiniMode mini_mode = MiniMode::None;

  // Cached top-down graph layout & diff view (updated in Open/OnEvent so
  // Render() stays pure).
  std::vector<GraphRow> graph_rows;
  int current_row_idx = 0;
  int graph_scroll_y = 0;

  org::UndoNodeId cached_diff_from = org::kInvalidUndoNodeId;
  org::UndoNodeId cached_diff_to = org::kInvalidUndoNodeId;
  UndoDiffMode cached_diff_mode = UndoDiffMode::VsParent;
  util::DiffResult cached_diff;
  std::vector<std::string> cached_diff_lines;
  int diff_scroll_y = 0;

  // Hit-test boxes populated by ftxui::reflect during Render().
  ftxui::Box pane_box = kEmptyBox;
  ftxui::Box graph_box = kEmptyBox;
  ftxui::Box diff_box = kEmptyBox;

  explicit Impl(UndoTreePaneHost h) : host(std::move(h)) {}

  Lang CurrentLang() const { return host.lang ? host.lang() : Lang::En; }

  std::string TrKey(TextKey k) const {
    return host.tr ? host.tr(k) : std::string(Tr(CurrentLang(), k));
  }

  void SetNote(std::string note) const {
    if (host.set_note) {
      host.set_note(std::move(note));
    }
  }

  // Computes top-down git-log-style branch graph with zero crossing rails:
  // root at row 0 col 0, branch 0 continues straight down (left), sibling
  // branches fork right (├─┐ / ├─┬─┐), and rightmost pending subtree emits
  // first so every parent strictly precedes its descendants.
  void RebuildGraph() {
    graph_rows.clear();
    current_row_idx = 0;
    if (!host.history) {
      return;
    }
    const auto& hist = host.history();
    if (hist.Empty() || hist.RootId() == org::kInvalidUndoNodeId) {
      return;
    }

    const org::UndoNodeId cur_id = hist.CurrentId();
    const org::UndoNodeId saved_id = hist.SavedId();

    // Active path = ancestors of cur_id (root -> cur_id) PLUS active_branch
    // descendants below cur_id so switching branches on a fork immediately
    // lights up the chosen outgoing rail in cyan.
    std::unordered_set<org::UndoNodeId> active_nodes;
    {
      org::UndoNodeId walk = cur_id;
      size_t guard = 0;
      while (walk != org::kInvalidUndoNodeId && guard++ <= hist.NodeCount()) {
        active_nodes.insert(walk);
        const auto* n = hist.Find(walk);
        if (!n) break;
        walk = n->parent_id;
      }
      walk = cur_id;
      guard = 0;
      while (walk != org::kInvalidUndoNodeId && guard++ <= hist.NodeCount()) {
        const auto* n = hist.Find(walk);
        if (!n || n->children.empty()) break;
        const size_t b = std::min(n->active_branch, n->children.size() - 1);
        walk = n->children[b];
        active_nodes.insert(walk);
      }
    }

    std::vector<org::UndoNodeId> open_lanes;
    open_lanes.push_back(hist.RootId());

    size_t step_guard = 0;
    const size_t max_steps = hist.NodeCount() + 4;
    while (!open_lanes.empty() && step_guard++ < max_steps) {
      const int lane = static_cast<int>(open_lanes.size()) - 1;
      const org::UndoNodeId nid = open_lanes.back();
      open_lanes.pop_back();
      const auto* node = hist.Find(nid);
      if (!node) {
        continue;
      }

      GraphRow row;
      row.is_connector = false;
      row.node_id = nid;
      row.node_lane = lane;
      row.on_active_path = active_nodes.contains(nid);
      row.is_current = (nid == cur_id);
      row.is_saved = (nid == saved_id);
      row.prefix_rails.reserve(static_cast<size_t>(lane));
      for (int c = 0; c < lane; ++c) {
        row.prefix_rails.push_back(
            {"│ ", active_nodes.contains(open_lanes[static_cast<size_t>(c)])});
      }
      if (row.is_current) {
        current_row_idx = static_cast<int>(graph_rows.size());
      }
      graph_rows.push_back(std::move(row));

      if (node->children.size() == 1) {
        open_lanes.push_back(node->children.front());
      } else if (node->children.size() > 1) {
        // Emit compact fork connector row: ├─┐ or ├─┬─┐.
        GraphRow conn;
        conn.is_connector = true;
        conn.node_lane = lane;
        const size_t k = node->children.size();
        const bool parent_active = active_nodes.contains(nid);
        const size_t active_child_idx =
            std::min(node->active_branch, k - 1);
        conn.prefix_rails.reserve(static_cast<size_t>(lane) + k);
        for (int c = 0; c < lane; ++c) {
          conn.prefix_rails.push_back(
              {"│ ",
               active_nodes.contains(open_lanes[static_cast<size_t>(c)])});
        }
        // Horizontal arm lights up from lane through active_child_idx.
        conn.prefix_rails.push_back(
            {"├", parent_active});
        conn.prefix_rails.push_back(
            {"─", parent_active && active_child_idx > 0});
        for (size_t ci = 1; ci < k; ++ci) {
          const bool is_last = (ci + 1 == k);
          if (is_last) {
            conn.prefix_rails.push_back(
                {"┐", parent_active && active_child_idx == ci});
          } else {
            conn.prefix_rails.push_back(
                {"┬", parent_active && active_child_idx >= ci});
            conn.prefix_rails.push_back(
                {"─", parent_active && active_child_idx > ci});
          }
        }
        graph_rows.push_back(std::move(conn));

        for (org::UndoNodeId cid : node->children) {
          open_lanes.push_back(cid);
        }
      }
    }
  }

  void EnsureCurrentRowVisible(int graph_vp_rows) {
    const int vp = std::max(1, graph_vp_rows);
    const int total = static_cast<int>(graph_rows.size());
    const int max_scroll = std::max(0, total - vp);
    if (current_row_idx < graph_scroll_y) {
      graph_scroll_y = current_row_idx;
    } else if (current_row_idx >= graph_scroll_y + vp) {
      graph_scroll_y = current_row_idx - vp + 1;
    }
    graph_scroll_y = std::clamp(graph_scroll_y, 0, max_scroll);
  }

  void RefreshDiffCache(bool force = false) {
    if (!diff_open || !host.history) {
      return;
    }
    const auto& hist = host.history();
    const org::UndoNodeId to_id = hist.CurrentId();
    const auto* cur = hist.Find(to_id);
    if (!cur) {
      cached_diff = {};
      cached_diff_lines.clear();
      return;
    }

    org::UndoNodeId from_id = org::kInvalidUndoNodeId;
    switch (diff_mode) {
      case UndoDiffMode::VsParent:
        from_id = cur->parent_id;
        break;
      case UndoDiffMode::VsEntry:
        from_id = entry_node_id;
        break;
      case UndoDiffMode::VsSaved:
        from_id = hist.SavedId();
        break;
    }

    if (!force && from_id == cached_diff_from && to_id == cached_diff_to &&
        diff_mode == cached_diff_mode) {
      return;
    }
    cached_diff_from = from_id;
    cached_diff_to = to_id;
    cached_diff_mode = diff_mode;
    diff_scroll_y = 0;

    std::string old_src;
    if (from_id != org::kInvalidUndoNodeId) {
      if (auto s = hist.ReconstructSource(from_id)) {
        old_src = std::move(*s);
      }
    }
    const std::string& new_src = hist.CurrentSource();
    if (from_id == org::kInvalidUndoNodeId) {
      cached_diff = util::MakeUnifiedDiff("document.org", "", new_src,
                                          /*is_new_file=*/true, 2);
    } else {
      cached_diff = util::MakeUnifiedDiff("document.org", old_src, new_src,
                                          /*is_new_file=*/false, 2);
    }
    cached_diff_lines = SplitLinesCopy(cached_diff.text);
  }

  int GraphViewportRows(int pane_rows) const noexcept {
    // Header (1) + separator (1) + footer (2) = 4 rows overhead.
    const int body = std::max(3, pane_rows - 4);
    if (!diff_open || body < 8) {
      return body;
    }
    return std::max(3, (body * 55) / 100);
  }

  int DiffViewportRows(int pane_rows) const noexcept {
    if (!diff_open) {
      return 0;
    }
    const int body = std::max(3, pane_rows - 4);
    if (body < 8) {
      return 0;
    }
    // Subtract graph rows + diff separator (1) + diff header (1).
    return std::max(2, body - GraphViewportRows(pane_rows) - 2);
  }

  void PreviewCurrent(int pane_rows) {
    if (!host.history) {
      return;
    }
    const org::UndoNodeId cur_id = host.history().CurrentId();
    if (host.on_preview_node) {
      host.on_preview_node(cur_id);
    }
    RebuildGraph();
    EnsureCurrentRowVisible(GraphViewportRows(pane_rows));
    RefreshDiffCache();
  }

  void RefreshAfterBranchChange(int pane_rows, bool content_changed) {
    if (content_changed && host.on_preview_node && host.history) {
      host.on_preview_node(host.history().CurrentId());
    }
    RebuildGraph();
    EnsureCurrentRowVisible(GraphViewportRows(pane_rows));
    RefreshDiffCache();
  }
};

UndoTreePane::UndoTreePane(UndoTreePaneHost host)
    : impl_(std::make_unique<Impl>(std::move(host))) {}

UndoTreePane::~UndoTreePane() = default;
UndoTreePane::UndoTreePane(UndoTreePane&&) noexcept = default;
UndoTreePane& UndoTreePane::operator=(UndoTreePane&&) noexcept = default;

bool UndoTreePane::IsOpen() const noexcept { return impl_ && impl_->open; }

int UndoTreePane::PreferredWidth(int term_cols) const noexcept {
  const int preferred = std::clamp((term_cols * 38) / 100, 32, 54);
  return std::min(preferred, std::max(24, term_cols - 26));
}

bool UndoTreePane::DiffOpen() const noexcept {
  return impl_ && impl_->diff_open;
}
UndoDiffMode UndoTreePane::DiffMode() const noexcept {
  return impl_ ? impl_->diff_mode : UndoDiffMode::VsParent;
}
bool UndoTreePane::ShowTimestamps() const noexcept {
  return impl_ && impl_->show_timestamps;
}

void UndoTreePane::Open(org::DocSnapshot entry_snapshot,
                        bool restore_edit_mode,
                        int pane_rows) {
  impl_->open = true;
  impl_->restore_edit_mode = restore_edit_mode;
  impl_->mini_mode = MiniMode::None;
  impl_->entry_snapshot = std::move(entry_snapshot);
  if (impl_->host.history) {
    const auto& hist = impl_->host.history();
    impl_->entry_nav_state = hist.SnapshotNavigationState();
    impl_->entry_node_id = hist.CurrentId();
  }
  impl_->RebuildGraph();
  impl_->graph_scroll_y = 0;
  impl_->EnsureCurrentRowVisible(impl_->GraphViewportRows(pane_rows));
  impl_->RefreshDiffCache(/*force=*/true);
}

void UndoTreePane::CommitAndClose() {
  if (!impl_->open) {
    return;
  }
  const bool restore_edit = impl_->restore_edit_mode;
  impl_->open = false;
  impl_->restore_edit_mode = false;
  impl_->mini_mode = MiniMode::None;
  impl_->entry_snapshot = {};
  if (impl_->host.on_closed) {
    impl_->host.on_closed(restore_edit);
  }
}

void UndoTreePane::AbortAndClose() {
  if (!impl_->open) {
    return;
  }
  const bool restore_edit = impl_->restore_edit_mode;
  impl_->open = false;
  impl_->restore_edit_mode = false;
  impl_->mini_mode = MiniMode::None;
  if (impl_->host.history) {
    impl_->host.history().RestoreNavigationState(impl_->entry_nav_state);
  }
  org::DocSnapshot snap = std::move(impl_->entry_snapshot);
  impl_->entry_snapshot = {};
  if (impl_->host.on_restore_entry) {
    impl_->host.on_restore_entry(std::move(snap));
  }
  if (impl_->host.on_closed) {
    impl_->host.on_closed(restore_edit);
  }
}

bool UndoTreePane::ContainsPoint(int x, int y) const noexcept {
  return impl_ && impl_->open && HitBox(impl_->pane_box, x, y);
}

ftxui::Element UndoTreePane::Render(int pane_width, int pane_rows) {
  using namespace ftxui;
  const int pw = std::max(16, pane_width);
  const int pr = std::max(6, pane_rows);
  const Lang lang = impl_->CurrentLang();

  const org::DocHistory* hist =
      impl_->host.history ? &impl_->host.history() : nullptr;
  const size_t node_count = hist ? hist->NodeCount() : 0;
  const size_t branch_count = hist ? hist->BranchCount() : 0;

  // Header bar.
  const std::string stats =
      std::to_string(node_count) + " " + impl_->TrKey(TextKey::UndoTreeNodesWord) +
      " · " + std::to_string(branch_count) + " " +
      impl_->TrKey(TextKey::UndoTreeBranchesWord);
  Element header = hbox({
      text(" " + impl_->TrKey(TextKey::UndoTreeTitle)) | bold |
          color(Color::CyanLight),
      filler(),
      text(stats + " ") | dim,
  });

  // Graph viewport.
  const int g_vp = impl_->GraphViewportRows(pr);
  const int total_g = static_cast<int>(impl_->graph_rows.size());
  const int g_scroll =
      std::clamp(impl_->graph_scroll_y, 0, std::max(0, total_g - g_vp));
  const int text_cols = std::max(8, pw - 2);

  Elements g_elems;
  g_elems.reserve(static_cast<size_t>(g_vp));
  for (int i = 0; i < g_vp; ++i) {
    const int idx = g_scroll + i;
    if (idx >= total_g) {
      g_elems.push_back(text(""));
      continue;
    }
    const auto& row = impl_->graph_rows[static_cast<size_t>(idx)];
    Elements parts;
    parts.push_back(text(" "));
    int used_cols = 1;
    for (const auto& seg : row.prefix_rails) {
      Element re = text(seg.glyph);
      re = seg.active ? (std::move(re) | color(Color::CyanLight))
                      : (std::move(re) | dim);
      parts.push_back(std::move(re));
      used_cols += ftxui::string_width(seg.glyph);
    }

    if (row.is_connector || !hist) {
      g_elems.push_back(hbox(std::move(parts)));
      continue;
    }

    const org::UndoNode* node = hist->Find(row.node_id);
    if (!node) {
      g_elems.push_back(hbox(std::move(parts)));
      continue;
    }

    // Node glyph: ● current, ★ saved, ○ regular.
    if (row.is_current) {
      parts.push_back(text("●") | bold | color(Color::YellowLight));
      used_cols += 1;
      if (row.is_saved) {
        parts.push_back(text("★") | bold | color(Color::GreenLight));
        used_cols += 1;
      }
    } else if (row.is_saved) {
      parts.push_back(text("★") | bold | color(Color::GreenLight));
      used_cols += 1;
    } else {
      Element dot = text("○");
      dot = row.on_active_path ? (std::move(dot) | color(Color::CyanLight))
                               : (std::move(dot) | dim);
      parts.push_back(std::move(dot));
      used_cols += 1;
    }
    parts.push_back(text(" "));
    used_cols += 1;

    // Optional register badges [a][1].
    std::string reg_str;
    for (char rk : hist->RegistersForNode(row.node_id)) {
      reg_str.push_back('[');
      reg_str.push_back(rk);
      reg_str.push_back(']');
    }
    if (!reg_str.empty()) {
      reg_str.push_back(' ');
    }

    // Optional right-aligned timestamp column.
    std::string ts_str;
    if (impl_->show_timestamps) {
      ts_str = " " + FormatLocalTimeHms(node->timestamp_unix);
    }
    const int ts_cols = ftxui::string_width(ts_str);
    const int reg_cols = ftxui::string_width(reg_str);
    const int avail_label = std::max(4, text_cols - used_cols - reg_cols - ts_cols);

    std::string desc = EditKindShortLabel(lang, node->kind);
    if (!node->label.empty()) {
      desc += " " + node->label;
    }
    desc = TruncateDisplayCols(desc, avail_label);

    if (!reg_str.empty()) {
      parts.push_back(text(reg_str) | bold | color(Color::MagentaLight));
    }
    Element label_el = text(desc);
    if (node->kind == org::EditKind::LlmError) {
      label_el = std::move(label_el) | color(Color::RGB(248, 113, 113));
    } else if (row.is_current) {
      label_el = std::move(label_el) | bold;
    } else if (!row.on_active_path) {
      label_el = std::move(label_el) | dim;
    }
    parts.push_back(std::move(label_el));

    if (!ts_str.empty()) {
      parts.push_back(filler());
      parts.push_back(text(ts_str) | dim);
    } else {
      parts.push_back(filler());
    }

    Element line_el = hbox(std::move(parts));
    if (row.is_current) {
      line_el = std::move(line_el) | bgcolor(Color::RGB(42, 54, 72));
    }
    g_elems.push_back(std::move(line_el));
  }

  Element graph_pane = hbox({
                           vbox(std::move(g_elems)) | flex,
                           MakeScrollbar(total_g, g_vp, g_scroll, false, nullptr),
                       }) |
                       size(HEIGHT, EQUAL, g_vp) | reflect(impl_->graph_box);

  Elements stack;
  stack.push_back(std::move(header));
  stack.push_back(separatorLight() | dim);
  stack.push_back(std::move(graph_pane));

  // Optional diff sub-pane.
  const int d_vp = impl_->DiffViewportRows(pr);
  if (impl_->diff_open && d_vp > 0) {
    TextKey mode_key = TextKey::UndoTreeDiffVsParent;
    if (impl_->diff_mode == UndoDiffMode::VsEntry) {
      mode_key = TextKey::UndoTreeDiffVsEntry;
    } else if (impl_->diff_mode == UndoDiffMode::VsSaved) {
      mode_key = TextKey::UndoTreeDiffVsSaved;
    }
    const std::string diff_stats =
        "+" + std::to_string(impl_->cached_diff.added) + "/-" +
        std::to_string(impl_->cached_diff.removed);
    Element diff_hdr = hbox({
        text(" " + impl_->TrKey(mode_key)) | bold | color(Color::Cyan),
        filler(),
        text(diff_stats + " ") | dim,
    });

    const int total_d = static_cast<int>(impl_->cached_diff_lines.size());
    const int d_scroll =
        std::clamp(impl_->diff_scroll_y, 0, std::max(0, total_d - d_vp));
    Elements d_elems;
    d_elems.reserve(static_cast<size_t>(d_vp));
    if (total_d == 0) {
      d_elems.push_back(
          text(" " + impl_->TrKey(TextKey::UndoTreeDiffEmpty)) | dim);
      for (int i = 1; i < d_vp; ++i) {
        d_elems.push_back(text(""));
      }
    } else {
      for (int i = 0; i < d_vp; ++i) {
        const int idx = d_scroll + i;
        if (idx >= total_d) {
          d_elems.push_back(text(""));
          continue;
        }
        const std::string& raw_line =
            impl_->cached_diff_lines[static_cast<size_t>(idx)];
        const std::string trimmed =
            TruncateDisplayCols(raw_line, std::max(6, text_cols - 1));
        Element le = text(" " + trimmed);
        if (raw_line.starts_with("@@")) {
          le = std::move(le) | color(Color::CyanLight);
        } else if (raw_line.starts_with("+++") || raw_line.starts_with("---")) {
          le = std::move(le) | bold | dim;
        } else if (raw_line.starts_with('+')) {
          le = std::move(le) | color(Color::GreenLight);
        } else if (raw_line.starts_with('-')) {
          le = std::move(le) | color(Color::RGB(248, 113, 113));
        } else {
          le = std::move(le) | dim;
        }
        d_elems.push_back(std::move(le));
      }
    }
    Element diff_pane = hbox({
                            vbox(std::move(d_elems)) | flex,
                            MakeScrollbar(total_d, d_vp, d_scroll, false, nullptr),
                        }) |
                        size(HEIGHT, EQUAL, d_vp) | reflect(impl_->diff_box);

    stack.push_back(separatorLight() | dim);
    stack.push_back(std::move(diff_hdr));
    stack.push_back(std::move(diff_pane));
  } else {
    impl_->diff_box = kEmptyBox;
  }

  // Footer (2 rows: selected node summary / register prompt + compact hints).
  stack.push_back(separatorLight() | dim);
  if (impl_->mini_mode != MiniMode::None) {
    std::string bound;
    if (hist) {
      for (const auto& [k, nid] : hist->Registers()) {
        (void)nid;
        bound += " [";
        bound.push_back(k);
        bound.push_back(']');
      }
    }
    const std::string prompt =
        impl_->TrKey(impl_->mini_mode == MiniMode::StoreRegister
                         ? TextKey::UndoTreeRegisterStorePrompt
                         : TextKey::UndoTreeRegisterJumpPrompt) +
        bound;
    stack.push_back(
        text(" " + TruncateDisplayCols(prompt, std::max(8, pw - 2))) | bold |
        color(Color::YellowLight));
  } else {
    std::string meta = " ";
    if (hist) {
      if (const auto* cur = hist->Find(hist->CurrentId())) {
        meta += "#" + std::to_string(cur->id) + " · " +
                EditKindShortLabel(lang, cur->kind);
        if (cur->parent_id != org::kInvalidUndoNodeId) {
          meta += " (+" + std::to_string(cur->lines_added) + "/-" +
                  std::to_string(cur->lines_removed) + ")";
        }
        meta += " · " + FormatLocalTimeHms(cur->timestamp_unix);
      }
    }
    stack.push_back(
        text(TruncateDisplayCols(meta, std::max(8, pw - 1))) | dim);
  }
  stack.push_back(
      text(" " + TruncateDisplayCols(impl_->TrKey(TextKey::UndoTreeHint),
                                     std::max(8, pw - 2))) |
      dim);

  return vbox(std::move(stack)) | size(WIDTH, EQUAL, pw) |
         size(HEIGHT, EQUAL, pr) | reflect(impl_->pane_box);
}

bool UndoTreePane::OnEvent(ftxui::Event event, int pane_width, int pane_rows) {
  (void)pane_width;
  using namespace ftxui;
  if (!impl_->open || !impl_->host.history) {
    return false;
  }
  auto& hist = impl_->host.history();

  // Mouse handling inside pane.
  if (event.is_mouse()) {
    const auto& m = event.mouse();
    if (!HitBox(impl_->pane_box, m.x, m.y)) {
      return false;
    }
    if (impl_->diff_open && HitBox(impl_->diff_box, m.x, m.y)) {
      const int d_vp = impl_->DiffViewportRows(pane_rows);
      const int max_d = std::max(
          0, static_cast<int>(impl_->cached_diff_lines.size()) - d_vp);
      if (m.button == Mouse::WheelUp) {
        impl_->diff_scroll_y = std::clamp(impl_->diff_scroll_y - 3, 0, max_d);
        return true;
      }
      if (m.button == Mouse::WheelDown) {
        impl_->diff_scroll_y = std::clamp(impl_->diff_scroll_y + 3, 0, max_d);
        return true;
      }
      return true;
    }
    if (HitBox(impl_->graph_box, m.x, m.y)) {
      const int g_vp = impl_->GraphViewportRows(pane_rows);
      const int max_g =
          std::max(0, static_cast<int>(impl_->graph_rows.size()) - g_vp);
      if (m.button == Mouse::WheelUp) {
        impl_->graph_scroll_y = std::clamp(impl_->graph_scroll_y - 3, 0, max_g);
        return true;
      }
      if (m.button == Mouse::WheelDown) {
        impl_->graph_scroll_y = std::clamp(impl_->graph_scroll_y + 3, 0, max_g);
        return true;
      }
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
        impl_->graph_scroll_y = std::clamp(impl_->graph_scroll_y, 0, max_g);
        const int clicked =
            impl_->graph_scroll_y + (m.y - impl_->graph_box.y_min);
        if (clicked >= 0 &&
            clicked < static_cast<int>(impl_->graph_rows.size())) {
          const auto& r = impl_->graph_rows[static_cast<size_t>(clicked)];
          if (!r.is_connector && r.node_id != org::kInvalidUndoNodeId) {
            impl_->mini_mode = MiniMode::None;
            if (hist.JumpToNode(r.node_id).has_value()) {
              impl_->PreviewCurrent(pane_rows);
            }
          }
        }
        return true;
      }
    }
    return true;
  }

  // Register store/jump mini-mode.
  if (impl_->mini_mode != MiniMode::None) {
    if (event == Event::Escape || event == Event::CtrlG) {
      impl_->mini_mode = MiniMode::None;
      return true;
    }
    if (event.is_character() && event.character().size() == 1) {
      const char key = event.character()[0];
      if (org::DocHistory::IsValidRegisterKey(key)) {
        const MiniMode mode = impl_->mini_mode;
        impl_->mini_mode = MiniMode::None;
        if (mode == MiniMode::StoreRegister) {
          if (hist.SetRegister(key, hist.CurrentId())) {
            impl_->SetNote(impl_->TrKey(TextKey::UndoTreeRegisterStoredPrefix) +
                           "[" + std::string(1, key) + "]");
            impl_->RebuildGraph();
          }
        } else {
          if (const auto target = hist.RegisterNode(key)) {
            if (hist.JumpToNode(*target).has_value()) {
              impl_->PreviewCurrent(pane_rows);
            }
          } else {
            impl_->SetNote(impl_->TrKey(TextKey::UndoTreeRegisterNotSet));
          }
        }
        return true;
      }
    }
    return true;
  }

  // Commit / abort.
  if (event == Event::Return || event == Event::Character('q') ||
      event == Event::AltZ || IsAltLetter(event, 'z')) {
    CommitAndClose();
    return true;
  }
  if (event == Event::Escape || event == Event::CtrlG) {
    AbortAndClose();
    return true;
  }

  // Emacs top-down navigation: ↑ = parent (Undo), ↓ = child (Redo),
  // ←/→ = sibling branch switching.
  if (event == Event::ArrowUp || event == Event::Character('k') ||
      event == Event::Character('p')) {
    if (hist.Undo().has_value()) {
      impl_->PreviewCurrent(pane_rows);
    }
    return true;
  }
  if (event == Event::ArrowDown || event == Event::Character('j') ||
      event == Event::Character('n')) {
    if (hist.Redo().has_value()) {
      impl_->PreviewCurrent(pane_rows);
    }
    return true;
  }
  if (event == Event::ArrowLeft || event == Event::Character('h') ||
      event == Event::Character('b')) {
    const org::UndoNodeId before_id = hist.CurrentId();
    if (auto res = hist.SwitchSiblingBranch(-1)) {
      impl_->RefreshAfterBranchChange(pane_rows, res->node_id != before_id);
    }
    return true;
  }
  if (event == Event::ArrowRight || event == Event::Character('l') ||
      event == Event::Character('f')) {
    const org::UndoNodeId before_id = hist.CurrentId();
    if (auto res = hist.SwitchSiblingBranch(+1)) {
      impl_->RefreshAfterBranchChange(pane_rows, res->node_id != before_id);
    }
    return true;
  }
  if (event == Event::Home) {
    if (hist.JumpToNode(hist.RootId()).has_value()) {
      impl_->PreviewCurrent(pane_rows);
    }
    return true;
  }
  if (event == Event::End) {
    org::UndoNodeId leaf = hist.CurrentId();
    size_t guard = 0;
    while (guard++ <= hist.NodeCount()) {
      const auto* n = hist.Find(leaf);
      if (!n || n->children.empty()) break;
      leaf = n->children[std::min(n->active_branch, n->children.size() - 1)];
    }
    if (leaf != hist.CurrentId() && hist.JumpToNode(leaf).has_value()) {
      impl_->PreviewCurrent(pane_rows);
    }
    return true;
  }

  // Diff toggle & mode cycle.
  if (event == Event::Character('d')) {
    impl_->diff_open = !impl_->diff_open;
    impl_->EnsureCurrentRowVisible(impl_->GraphViewportRows(pane_rows));
    impl_->RefreshDiffCache(/*force=*/true);
    return true;
  }
  if (event == Event::Character('D')) {
    if (!impl_->diff_open) {
      impl_->diff_open = true;
    } else {
      switch (impl_->diff_mode) {
        case UndoDiffMode::VsParent:
          impl_->diff_mode = UndoDiffMode::VsEntry;
          break;
        case UndoDiffMode::VsEntry:
          impl_->diff_mode = UndoDiffMode::VsSaved;
          break;
        case UndoDiffMode::VsSaved:
          impl_->diff_mode = UndoDiffMode::VsParent;
          break;
      }
    }
    impl_->EnsureCurrentRowVisible(impl_->GraphViewportRows(pane_rows));
    impl_->RefreshDiffCache(/*force=*/true);
    return true;
  }
  if (impl_->diff_open &&
      (event == Event::ArrowUpCtrl || event == Event::Character('[') ||
       event == Event::PageUp)) {
    const int d_vp = impl_->DiffViewportRows(pane_rows);
    const int max_d =
        std::max(0, static_cast<int>(impl_->cached_diff_lines.size()) - d_vp);
    impl_->diff_scroll_y = std::clamp(impl_->diff_scroll_y - 4, 0, max_d);
    return true;
  }
  if (impl_->diff_open &&
      (event == Event::ArrowDownCtrl || event == Event::Character(']') ||
       event == Event::PageDown)) {
    const int d_vp = impl_->DiffViewportRows(pane_rows);
    const int max_d =
        std::max(0, static_cast<int>(impl_->cached_diff_lines.size()) - d_vp);
    impl_->diff_scroll_y = std::clamp(impl_->diff_scroll_y + 4, 0, max_d);
    return true;
  }

  // Timestamps toggle.
  if (event == Event::Character('t')) {
    impl_->show_timestamps = !impl_->show_timestamps;
    return true;
  }

  // Jump to saved-on-disk node ★.
  if (event == Event::Character('s')) {
    if (hist.SavedId() != org::kInvalidUndoNodeId &&
        hist.JumpToNode(hist.SavedId()).has_value()) {
      impl_->PreviewCurrent(pane_rows);
      impl_->SetNote(impl_->TrKey(TextKey::UndoTreeJumpedSaved));
    } else {
      impl_->SetNote(impl_->TrKey(TextKey::UndoTreeNoSaved));
    }
    return true;
  }

  // Registers.
  if (event == Event::Character('m')) {
    impl_->mini_mode = MiniMode::StoreRegister;
    return true;
  }
  if (event == Event::Character('r')) {
    impl_->mini_mode = MiniMode::JumpRegister;
    return true;
  }

  // Manual prune of inactive branch rooted at selected node.
  if (event == Event::Character('x')) {
    const org::UndoNodeId cur_id = hist.CurrentId();
    const auto* cur_node = hist.Find(cur_id);
    if (!cur_node || cur_id == hist.RootId() ||
        cur_id == impl_->entry_node_id ||
        hist.IsAncestorOf(cur_id, impl_->entry_node_id) ||
        (hist.SavedId() != org::kInvalidUndoNodeId &&
         hist.IsAncestorOf(cur_id, hist.SavedId()))) {
      impl_->SetNote(impl_->TrKey(TextKey::UndoTreePruneProtected));
      return true;
    }
    const org::UndoNodeId parent_id = cur_node->parent_id;
    // Step to parent first so PruneBranch allows removing cur_id's subtree.
    if (hist.JumpToNode(parent_id).has_value() &&
        hist.PruneBranch(cur_id) == org::PruneBranchResult::Ok) {
      impl_->PreviewCurrent(pane_rows);
      impl_->SetNote(impl_->TrKey(TextKey::UndoTreePruned));
    } else {
      (void)hist.JumpToNode(cur_id);
      impl_->SetNote(impl_->TrKey(TextKey::UndoTreePruneProtected));
    }
    return true;
  }

  return true;
}

}  // namespace orgness::ui
