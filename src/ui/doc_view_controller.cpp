#include "ui/doc_view_internal.hpp"

#include "ftxui-kitty/component/component.hpp"
#include "llm/instructions.hpp"
#include "llm/policy.hpp"
#include "org/dialogue.hpp"
#include "org/parser.hpp"
#include "org/schedule.hpp"
#include "ui/session_manager.hpp"
#include "util/file_kind.hpp"
#include "util/log.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <limits>
#include <ranges>
#include <utility>

namespace orgness::ui {

std::unordered_set<std::string>
DocViewController::Impl::SnapshotFoldedNodeIds() const {
  std::unordered_set<std::string> out;
  for (const auto& seg : segments) {
    const int line =
        org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
    if (org_view.IsLineFolded(line)) {
      out.insert(seg.node_id);
    }
  }
  return out;
}

std::unordered_set<std::string>
DocViewController::Impl::SnapshotBodyFoldedNodeIds() const {
  std::unordered_set<std::string> out;
  for (const auto& seg : segments) {
    const int line =
        org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
    if (org_view.IsLineBodyFolded(line)) {
      out.insert(seg.node_id);
    }
  }
  return out;
}

std::vector<org::InnerFoldState> DocViewController::Impl::SnapshotInnerFolds()
    const {
  std::vector<org::InnerFoldState> out;
  const auto& snap = org_view.Snapshot();
  for (const auto& f : snap.folds) {
    if (f.kind == ftxui_org::FoldKind::Section || f.start_line < 0 ||
        f.start_line >= snap.LineCount()) {
      continue;
    }
    const size_t b = snap.line_starts[static_cast<size_t>(f.start_line)];
    for (const auto& seg : segments) {
      if (b >= seg.view_start && b < seg.view_start + seg.length) {
        const int head_line =
            org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
        if (f.start_line > head_line) {
          out.push_back({seg.node_id, f.start_line - head_line,
                         org_view.IsLineFolded(f.start_line)});
        }
        break;
      }
    }
  }
  return out;
}

void DocViewController::Impl::RestoreInnerFolds(
    const std::vector<org::InnerFoldState>& states,
    std::string_view skip_node_id) {
  if (states.empty()) {
    return;
  }
  const auto& snap = org_view.Snapshot();
  std::unordered_set<int> non_section_starts;
  non_section_starts.reserve(snap.folds.size());
  for (const auto& f : snap.folds) {
    if (f.kind != ftxui_org::FoldKind::Section) {
      non_section_starts.insert(f.start_line);
    }
  }
  for (const auto& st : states) {
    if (!skip_node_id.empty() && st.node_id == skip_node_id) {
      continue;
    }
    const auto* seg = FindSegment(st.node_id);
    if (!seg) continue;
    const int head_line =
        org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
    const int target_line = head_line + st.rel_line;
    if (non_section_starts.contains(target_line)) {
      org_view.SetLineFolded(target_line, st.folded);
    }
  }
}

void DocViewController::Impl::ApplyFoldSets(
    const std::unordered_set<std::string>& folded_ids,
    const std::unordered_set<std::string>& body_folded_ids) {
  std::unordered_set<int> body_lines;
  for (const auto& seg : segments) {
    const int line =
        org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
    const bool fold = folded_ids.contains(seg.node_id);
    org_view.SetLineFolded(line, fold);
    if (!fold && body_folded_ids.contains(seg.node_id)) {
      body_lines.insert(line);
    }
  }
  org_view.SetBodyFoldedLines(std::move(body_lines));
}

void DocViewController::Impl::RefreshReadonlyHeadlines() {
  std::unordered_set<int> readonly_heads;
  const auto& snap = org_view.Snapshot();
  const auto& hl_lines = snap.headline_lines;
  for (const auto& seg : segments) {
    if (!org::IsNodeReadOnly(doc, seg.node_id)) {
      continue;
    }
    const size_t seg_end = seg.view_start + seg.length;
    const int start_ln =
        org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
    readonly_heads.insert(start_ln);
    auto it = std::lower_bound(hl_lines.begin(), hl_lines.end(), start_ln);
    for (; it != hl_lines.end(); ++it) {
      const uint32_t lb = snap.line_starts[static_cast<size_t>(*it)];
      if (lb >= seg_end) break;
      if (lb >= seg.view_start) {
        readonly_heads.insert(*it);
      }
    }
  }
  org_view.SetReadonlyHeadlineLines(std::move(readonly_heads));
}

void DocViewController::Impl::RefreshErrorLines() {
  std::unordered_set<int> error_lines;
  const auto& snap = org_view.Snapshot();
  const int line_count = snap.LineCount();
  if (line_count <= 0) {
    org_view.ClearErrorLines();
    return;
  }
  for (const auto& seg : segments) {
    const auto* n = doc.Find(seg.node_id);
    if (!n || n->status != org::NodeStatus::Error) {
      continue;
    }
    const int start_ln =
        org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
    const size_t end_byte =
        seg.length > 0 ? (seg.view_start + seg.length - 1) : seg.view_start;
    const int end_ln =
        std::min(line_count - 1,
                 org_view.LineForByte(static_cast<uint32_t>(end_byte)));
    std::vector<std::pair<int, int>> drawer_ranges;
    for (const auto& f : snap.folds) {
      if ((f.kind == ftxui_org::FoldKind::PropertyDrawer ||
           f.kind == ftxui_org::FoldKind::Drawer) &&
          f.start_line >= start_ln && f.start_line <= end_ln) {
        drawer_ranges.emplace_back(f.start_line, f.end_line);
      }
    }
    for (int ln = start_ln; ln <= end_ln; ++ln) {
      if (ln == start_ln) {
        error_lines.insert(ln);
        continue;
      }
      bool in_drawer = false;
      for (const auto& [dlo, dhi] : drawer_ranges) {
        if (ln >= dlo && ln <= dhi) {
          in_drawer = true;
          break;
        }
      }
      if (!in_drawer) {
        error_lines.insert(ln);
      }
    }
  }
  org_view.SetErrorLines(std::move(error_lines));
}

bool DocViewController::Impl::LoadIntoViewImpl(
    bool use_initial_collapsed,
    const std::unordered_set<std::string>& preserve_folded,
    std::optional<size_t> extra_nl_at,
    bool preserve_scroll) {
  const int prev_cw = ContentWidth();
  const int prev_vp = PaneRows();
  const int prev_scroll = org_view.ScrollY();
  std::string prev_anchor_id;
  int prev_anchor_offset = -1;
  const bool in_preamble =
      segments.empty() ||
      org_view.CursorSourceLine() <
          org_view.LineForByte(
              static_cast<uint32_t>(segments.front().view_start));
  if (preserve_scroll && !use_initial_collapsed && !in_preamble) {
    prev_anchor_id = ActiveNodeId();
    if (const auto* seg = FindSegment(prev_anchor_id)) {
      const int old_line =
          org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
      if (const auto hit = org_view.FindVisibleRowForLine(old_line, prev_cw)) {
        const int off = hit->visual_row - prev_scroll;
        if (off >= 0 && off < prev_vp) {
          prev_anchor_offset = off;
        }
      }
    }
  }
  const auto prev_body_folded = (filter_active && !thread_mode)
                                    ? SnapshotBodyFoldedNodeIds()
                                    : std::unordered_set<std::string>{};
  segments.clear();
  int base_level = 1;

  if (!narrow_root_id.empty() && !doc.Find(narrow_root_id)) {
    narrow_root_id.clear();
    saved_folded_outside_narrow.clear();
  }
  const bool same_view_mode = (thread_mode == last_loaded_thread_mode &&
                               narrow_root_id == last_loaded_narrow_root_id);
  last_loaded_thread_mode = thread_mode;
  last_loaded_narrow_root_id = narrow_root_id;

  // Fast path for localized edits in full-document mode: patch org_view via a
  // single line-aligned incremental ReplaceRange instead of discarding the
  // tree-sitter parse tree with SetSource().
  bool used_incremental = false;
  bool applied_extra_nl = false;
  if (!use_initial_collapsed && !thread_mode && narrow_root_id.empty() &&
      same_view_mode && !org_view.IsEditing() &&
      !org_view.Snapshot().source.empty()) {
    const bool want_extra_nl =
        extra_nl_at.has_value() && *extra_nl_at <= doc.raw_source.size();
    std::string extra_nl_storage;
    std::string_view new_src = doc.raw_source;
    if (want_extra_nl) {
      extra_nl_storage.reserve(doc.raw_source.size() + 1);
      extra_nl_storage.append(doc.raw_source, 0, *extra_nl_at);
      extra_nl_storage.push_back('\n');
      extra_nl_storage.append(doc.raw_source, *extra_nl_at, std::string::npos);
      new_src = extra_nl_storage;
    }
    const std::string& old_src = org_view.Snapshot().source;
    const size_t min_len = std::min(old_src.size(), new_src.size());
    size_t prefix = 0;
    while (prefix < min_len && old_src[prefix] == new_src[prefix]) {
      ++prefix;
    }
    if (prefix == old_src.size() && prefix == new_src.size()) {
      used_incremental = true;
      applied_extra_nl = want_extra_nl;
    } else {
      // Snap prefix back to a line boundary so ShiftLineSetForRange handles
      // whole-line insertions/deletions cleanly.
      while (prefix > 0 && old_src[prefix - 1] != '\n') {
        --prefix;
      }
      size_t suffix = 0;
      const size_t max_suffix = min_len - prefix;
      while (suffix < max_suffix &&
             old_src[old_src.size() - 1 - suffix] ==
                 new_src[new_src.size() - 1 - suffix]) {
        ++suffix;
      }
      while (suffix > 0) {
        const size_t oe = old_src.size() - suffix;
        const size_t ne = new_src.size() - suffix;
        const bool old_ok = (oe == 0 || old_src[oe - 1] == '\n');
        const bool new_ok = (ne == 0 || new_src[ne - 1] == '\n');
        if (old_ok && new_ok) {
          break;
        }
        --suffix;
      }
      const size_t old_end = old_src.size() - suffix;
      const size_t new_end = new_src.size() - suffix;
      const size_t churn = (old_end - prefix) + (new_end - prefix);
      if (old_src.size() < 4096 || churn < old_src.size() / 2) {
        const std::string_view replacement =
            new_src.substr(prefix, new_end - prefix);
        org_view.ReplaceRange(static_cast<uint32_t>(prefix),
                              static_cast<uint32_t>(old_end), replacement);
        used_incremental = true;
        applied_extra_nl = want_extra_nl;

        const auto& snap = org_view.Snapshot();
        const int start_line =
            org_view.LineForByte(static_cast<uint32_t>(prefix));
        const int end_line =
            (new_end > prefix)
                ? org_view.LineForByte(static_cast<uint32_t>(new_end - 1))
                : start_line;
        for (const auto& f : snap.folds) {
          if (f.start_line < start_line || f.start_line > end_line) {
            continue;
          }
          if (f.kind == ftxui_org::FoldKind::PropertyDrawer ||
              (f.kind == ftxui_org::FoldKind::Drawer &&
               !util::EqualsIgnoreCaseAscii(f.name, "THINKING"))) {
            org_view.SetLineFolded(f.start_line, !show_properties);
          } else if (f.kind == ftxui_org::FoldKind::Drawer) {
            org_view.SetLineFolded(f.start_line, !show_thinking);
          } else if (f.kind != ftxui_org::FoldKind::Section) {
            org_view.SetLineFolded(f.start_line, false);
          }
        }
      }
    }
  }

  if (used_incremental) {
    const size_t nl_pos = applied_extra_nl ? *extra_nl_at
                                           : std::numeric_limits<size_t>::max();
    org::TraversePreOrder(doc, [&](const org::OrgNode& n) {
      const std::string_view slice = doc.NodeRawSlice(n);
      const size_t vs =
          n.own_start_byte +
          (applied_extra_nl && n.own_start_byte > nl_pos ? 1 : 0);
      segments.push_back({n.id, vs, n.own_start_byte, slice.size()});
    });
    org_view.SetIndentBaseLevel(1);
    RefreshReadonlyHeadlines();
    RefreshErrorLines();
    if (!filter_active) {
      org_view.ClearBodyFoldedLines();
      org_view.ClearHighlightedLines();
    }
    for (const auto& seg : segments) {
      const int ln =
          org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
      org_view.SetLineFolded(ln, preserve_folded.contains(seg.node_id));
    }
    if (filter_active && !prev_body_folded.empty()) {
      std::unordered_set<int> body_lines;
      for (const auto& seg : segments) {
        if (!preserve_folded.contains(seg.node_id) &&
            prev_body_folded.contains(seg.node_id)) {
          body_lines.insert(
              org_view.LineForByte(static_cast<uint32_t>(seg.view_start)));
        }
      }
      org_view.SetBodyFoldedLines(std::move(body_lines));
    }
    RefreshSparseMatches();
  } else {
    std::string text_source;
    if (thread_mode && !thread_root_target.empty()) {
      for (const auto& id : org::BuildThreadPath(doc, thread_root_target)) {
        const auto* n = doc.Find(id);
        if (!n) continue;
        const std::string_view slice = doc.NodeRawSlice(*n);
        if (slice.empty()) continue;
        if (!text_source.empty()) {
          text_source += "\n\n";
        }
        segments.push_back(
            {n->id, text_source.size(), n->own_start_byte, slice.size()});
        text_source.append(slice);
      }
    } else if (!narrow_root_id.empty()) {
      if (const auto* root = doc.Find(narrow_root_id)) {
        base_level = root->level;
      }
      std::unordered_set<std::string_view> visited;
      auto collect = [&](this auto&& self, std::string_view id) -> void {
        const auto* n = doc.Find(id);
        if (!n || !visited.insert(n->id).second) return;
        const std::string_view slice = doc.NodeRawSlice(*n);
        if (!text_source.empty()) {
          text_source += "\n\n";
        }
        segments.push_back(
            {n->id, text_source.size(), n->own_start_byte, slice.size()});
        text_source.append(slice);
        for (const auto& cid : n->children) {
          self(cid);
        }
      };
      collect(narrow_root_id);
    } else {
      text_source = doc.raw_source;
      org::TraversePreOrder(doc, [&](const org::OrgNode& n) {
        const std::string_view slice = doc.NodeRawSlice(n);
        segments.push_back(
            {n.id, n.own_start_byte, n.own_start_byte, slice.size()});
      });
    }

    org_view.SetSource(std::move(text_source), /*apply_default_folds=*/true);
    org_view.SetIndentBaseLevel(base_level);
    RefreshReadonlyHeadlines();
    RefreshErrorLines();
    org_view.SetPropertiesFolded(!show_properties);
    org_view.SetDrawerFolded("THINKING", !show_thinking);
    if (!thread_mode) {
      for (const auto& seg : segments) {
        const auto* n = doc.Find(seg.node_id);
        if (!n) continue;
        const bool should_fold = use_initial_collapsed
                                     ? n->collapsed
                                     : preserve_folded.contains(seg.node_id);
        if (should_fold) {
          org_view.SetLineFolded(
              org_view.LineForByte(static_cast<uint32_t>(seg.view_start)),
              true);
        }
      }
      if (filter_active && !prev_body_folded.empty()) {
        std::unordered_set<int> body_lines;
        for (const auto& seg : segments) {
          if (!preserve_folded.contains(seg.node_id) &&
              prev_body_folded.contains(seg.node_id)) {
            body_lines.insert(
                org_view.LineForByte(static_cast<uint32_t>(seg.view_start)));
          }
        }
        org_view.SetBodyFoldedLines(std::move(body_lines));
      }
      RefreshSparseMatches();
    }
  }

  if (preserve_scroll && !use_initial_collapsed && same_view_mode) {
    int target_scroll = prev_scroll;
    if (!prev_anchor_id.empty() && prev_anchor_offset >= 0) {
      if (const auto* seg = FindSegment(prev_anchor_id)) {
        const int new_line =
            org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
        if (const auto hit =
                org_view.FindVisibleRowForLine(new_line, prev_cw)) {
          target_scroll = hit->visual_row - prev_anchor_offset;
        }
      }
    }
    org_view.SetScrollY(target_scroll, prev_cw, prev_vp);
  }
  NotifyDocChanged();
  return applied_extra_nl;
}

void DocViewController::Impl::LoadIntoView(
    bool use_initial_collapsed,
    const std::unordered_set<std::string>& preserve_folded) {
  (void)LoadIntoViewImpl(use_initial_collapsed, preserve_folded);
}

void DocViewController::Impl::MaybePromptCreateCwd(
    const std::string& prev_cwd_raw) {
  const std::string next_cwd_raw = org::GetTrimmedCwdKeyword(doc);
  if (next_cwd_raw.empty() || next_cwd_raw == prev_cwd_raw) {
    return;
  }
  const std::filesystem::path resolved = EffectiveCwd();
  if (resolved.empty()) {
    return;
  }
  std::error_code ec;
  if (std::filesystem::is_directory(resolved, ec)) {
    return;
  }
  if (std::filesystem::exists(resolved, ec)) {
    SetNote(TrKey(TextKey::NoteCwdNotDir));
    return;
  }
  if (host.on_prompt_create_cwd) {
    host.on_prompt_create_cwd(resolved);
  }
}

void DocViewController::Impl::WireCallbacks() {
  ftxui_org::OrgViewCallbacks cbs;
  cbs.on_follow_link = [this](const ftxui_org::LinkSpan& link) {
    if (link.kind == ftxui_org::LinkKind::Id) {
      const std::string target_id(std::string_view(link.target).substr(3));
      if (!doc.Find(target_id)) {
        SetNote("missing: " + target_id);
        return;
      }
      JumpToInternalNode(target_id, link.start_byte);
    } else if (link.kind == ftxui_org::LinkKind::Heading) {
      const std::string target_id =
          org::FindHeadingByLinkTarget(doc, link.target);
      if (target_id.empty()) {
        std::string_view label(link.target);
        while (!label.empty() &&
               (label.front() == '*' || label.front() == ' ')) {
          label.remove_prefix(1);
        }
        SetNote("missing: " + std::string(label));
        return;
      }
      JumpToInternalNode(target_id, link.start_byte);
    } else if (link.kind == ftxui_org::LinkKind::FootnoteRef ||
               link.kind == ftxui_org::LinkKind::FootnoteDef) {
      FollowFootnote(link);
    } else if (link.kind == ftxui_org::LinkKind::File) {
      const auto probe =
          util::ProbeFileLink(link.target, SessionDir(), EffectiveCwd());
      switch (probe.kind) {
        case util::FileKind::Text: {
          int line = probe.line;
          if (line == 0 && !probe.search.empty()) {
            line = util::FindTextAnchorLine(probe.path, probe.search);
            if (line == 0) SetNote(TrKey(TextKey::NoteAnchorNotFound));
          }
          if (host.on_open_file_editor) {
            host.on_open_file_editor(probe.path, line, probe.column);
          }
          break;
        }
        case util::FileKind::Image:
        case util::FileKind::Video:
          if (!host.kitty_active) {
            SetNote(TrKey(TextKey::NoteKittyRequired));
          } else if (host.on_open_media) {
            host.on_open_media(probe.path, probe.mime);
          }
          break;
        case util::FileKind::Missing:
          SetNote("missing: " + probe.path.filename().string());
          break;
        case util::FileKind::Directory:
          SetNote("directory: " + probe.path.filename().string());
          break;
        case util::FileKind::Other:
          SetNote(probe.mime.empty() ? "unsupported file" : probe.mime);
          break;
      }
    } else if (link.kind == ftxui_org::LinkKind::Url) {
      if (auto res = LaunchExternalUrl(link.target); res) {
        SetNote(TrKey(TextKey::NoteOpened));
      } else {
        SetNote(std::move(res.error()));
      }
    }
  };

  cbs.on_replace_text = [this](uint32_t start_byte, uint32_t old_end_byte,
                               std::string_view replacement) {
    bool applied = false;
    for (size_t si = 0; si < segments.size(); ++si) {
      const auto seg = segments[si];
      if (start_byte >= seg.view_start &&
          old_end_byte <= seg.view_start + seg.length) {
        org::OrgNode* edited_node = doc.Find(seg.node_id);
        if (edited_node && org::IsNodeReadOnly(doc, edited_node->id)) {
          SetNote(TrKey(TextKey::NoteReadOnly));
          return;
        }
        const size_t doc_pos = seg.doc_start + (start_byte - seg.view_start);
        const size_t old_len = old_end_byte - start_byte;
        if (doc_pos + old_len <= doc.raw_source.size() &&
            std::string_view(doc.raw_source).substr(doc_pos, old_len) !=
                replacement) {
          if (!checkbox_tx_pending) {
            checkbox_tx_before = CaptureDocSnapshot();
            checkbox_tx_pending = true;
          }
          const bool on_headline =
              edited_node && doc_pos >= edited_node->own_start_byte && [&]() {
                const size_t nl =
                    doc.raw_source.find('\n', edited_node->own_start_byte);
                return nl == std::string::npos || doc_pos + old_len <= nl;
              }();
          doc.raw_source.replace(doc_pos, old_len, replacement);
          const std::ptrdiff_t delta =
              static_cast<std::ptrdiff_t>(replacement.size()) -
              static_cast<std::ptrdiff_t>(old_len);
          const size_t old_doc_end = doc_pos + old_len;
          const size_t old_view_end = seg.view_start + seg.length;
          if (delta != 0) {
            for (auto& [nid, node] : doc.nodes) {
              (void)nid;
              if (node.own_start_byte >= old_doc_end) {
                node.own_start_byte = static_cast<size_t>(
                    static_cast<std::ptrdiff_t>(node.own_start_byte) + delta);
              }
              if (node.own_end_byte >= old_doc_end) {
                node.own_end_byte = static_cast<size_t>(
                    static_cast<std::ptrdiff_t>(node.own_end_byte) + delta);
              }
            }
            segments[si].length = static_cast<size_t>(
                static_cast<std::ptrdiff_t>(segments[si].length) + delta);
            for (size_t sj = 0; sj < segments.size(); ++sj) {
              if (sj == si) continue;
              if (segments[sj].view_start >= old_view_end) {
                segments[sj].view_start = static_cast<size_t>(
                    static_cast<std::ptrdiff_t>(segments[sj].view_start) +
                    delta);
              }
              if (segments[sj].doc_start >= old_doc_end) {
                segments[sj].doc_start = static_cast<size_t>(
                    static_cast<std::ptrdiff_t>(segments[sj].doc_start) +
                    delta);
              }
            }
          }
          if (edited_node) {
            if (on_headline) {
              const size_t nl =
                  doc.raw_source.find('\n', edited_node->own_start_byte);
              const size_t line_len =
                  (nl == std::string::npos ? doc.raw_source.size() : nl) -
                  edited_node->own_start_byte;
              const org::OrgDocument mini = org::ParseOrg(std::string_view(
                  doc.raw_source.data() + edited_node->own_start_byte,
                  line_len));
              if (!mini.root_ids.empty()) {
                if (const auto* rn = mini.Find(mini.root_ids.front())) {
                  edited_node->title = rn->title;
                }
              }
            } else {
              const org::OrgDocument mini =
                  org::ParseOrg(doc.NodeRawSlice(*edited_node));
              if (!mini.root_ids.empty()) {
                if (const auto* rn = mini.Find(mini.root_ids.front())) {
                  edited_node->body = rn->body;
                }
              }
            }
          }
          dirty = true;
          ++doc_revision;
          applied = true;
        }
        break;
      }
    }
    if (applied) {
      org_view.ReplaceRange(start_byte, old_end_byte, replacement);
    }
  };

  cbs.on_copy_block = [this](const ftxui_org::CodeBlockSpan&,
                             const std::string& content) {
    internal_clipboard = content;
    WriteClipboardText(content);
    SetNote(TrKey(TextKey::NoteCopied));
  };
  cbs.on_copy_selection = [this](const std::string& content) {
    internal_clipboard = content;
    WriteClipboardText(content);
    SetNote(TrKey(TextKey::NoteCopied));
  };

  org_view.SetCompletionProvider(
      [this](const ftxui_org::CompletionQuery& q)
          -> std::vector<ftxui_org::CompletionItem> {
        std::vector<ftxui_org::CompletionItem> out;
        const std::string q_up = util::ToUpperAscii(q.prefix);
        const std::filesystem::path ws =
            EffectiveCwd().empty() ? SessionDir() : EffectiveCwd();
        if (q.trigger == '/') {
          for (const auto& sk : llm::DiscoverSkills(ws)) {
            if (!q_up.empty() &&
                util::ToUpperAscii(sk.name).find(q_up) == std::string::npos) {
              continue;
            }
            ftxui_org::CompletionItem item;
            item.label = "/" + sk.name;
            item.detail = TruncateDisplayCols(sk.description, 34);
            item.insert_text = "/" + sk.name + " ";
            out.push_back(std::move(item));
            if (out.size() >= 8) break;
          }
          return out;
        }
        if (q.trigger == '@' && !ws.empty()) {
          const auto now = std::chrono::steady_clock::now();
          if (ws != completion_cached_cwd ||
              (now - completion_cache_ts) > std::chrono::seconds(3)) {
            completion_cached_cwd = ws;
            completion_cache_ts = now;
            completion_cached_files.clear();
            std::error_code ec;
            auto it = std::filesystem::recursive_directory_iterator(
                ws, std::filesystem::directory_options::skip_permission_denied,
                ec);
            for (const auto end =
                     std::filesystem::recursive_directory_iterator();
                 it != end && !ec && completion_cached_files.size() < 4000;
                 it.increment(ec)) {
              const auto& p = it->path();
              const std::string fname = p.filename().string();
              std::error_code tec;
              if (it->is_directory(tec) && !tec) {
                if (fname == ".git" || fname == "build" ||
                    fname == "node_modules" || fname.ends_with(".artifacts")) {
                  it.disable_recursion_pending();
                }
                continue;
              }
              if (it->is_regular_file(tec) && !tec &&
                  !llm::PolicyEngine::IsHardDeniedPath(p)) {
                const auto rel = p.lexically_relative(ws);
                if (!rel.empty()) {
                  completion_cached_files.push_back(rel.generic_string());
                }
              }
            }
            std::ranges::sort(completion_cached_files);
          }
          for (const auto& rel : completion_cached_files) {
            if (!q_up.empty() &&
                util::ToUpperAscii(rel).find(q_up) == std::string::npos) {
              continue;
            }
            ftxui_org::CompletionItem item;
            item.label = rel;
            item.detail = "@file";
            item.insert_text = "[[file:" + rel + "]]";
            out.push_back(std::move(item));
            if (out.size() >= 8) break;
          }
        }
        return out;
      });

  org_callbacks = std::move(cbs);
  ftxui::Component raw_view = ftxui_org::MakeOrgView({
      .model = &org_view,
      .callbacks = org_callbacks,
      .width = [this] { return ContentWidth(); },
      .height = [this] { return PaneRows(); },
      .focused = [this] { return host.is_focused ? host.is_focused() : true; },
  });
  org_component = ftxui::Renderer(raw_view, [this, raw_view] {
    ftxui::Element el = raw_view->Render();
    return HighlightActiveIndentGuides(std::move(el),
                                       ComputeActiveGuideOverlay());
  });
}

ActiveGuideOverlay DocViewController::Impl::ComputeActiveGuideOverlay() {
  ActiveGuideOverlay out;
  const auto& snap = org_view.Snapshot();
  const int line_count = snap.LineCount();
  if (line_count <= 0) {
    return out;
  }
  const int cw = ContentWidth();
  const int vp = PaneRows();
  const auto& rows = org_view.Rows(cw);
  if (rows.empty()) {
    return out;
  }

  int base_level = 1;
  if (!thread_mode && !narrow_root_id.empty()) {
    if (const auto* root = doc.Find(narrow_root_id)) {
      base_level = std::max(1, root->level);
    }
  }

  auto count_stars = [](std::string_view line) -> int {
    int n = 0;
    while (n < static_cast<int>(line.size()) &&
           line[static_cast<size_t>(n)] == '*') {
      ++n;
    }
    return n;
  };

  const int cur_line =
      std::clamp(org_view.CursorSourceLine(), 0, line_count - 1);
  const int cur_vrow = org_view.CursorVisualRow();

  struct BlockRange {
    int level = 0;
    int start_line = 0;
    int end_line = 0;
    bool closed = false;
  };
  std::vector<BlockRange> active;
  bool cur_is_headline = false;
  for (int hl : snap.headline_lines) {
    if (hl < 0 || hl >= line_count) {
      continue;
    }
    const int stars = count_stars(snap.LineText(hl));
    if (stars <= 0) {
      continue;
    }
    if (hl <= cur_line) {
      if (hl == cur_line) {
        cur_is_headline = true;
      }
      while (!active.empty() && active.back().level >= stars) {
        active.pop_back();
      }
      active.push_back(BlockRange{stars, hl, line_count - 1, false});
    } else {
      bool any_open = false;
      for (auto& blk : active) {
        if (!blk.closed) {
          if (blk.level >= stars) {
            blk.end_line = hl - 1;
            blk.closed = true;
          } else {
            any_open = true;
          }
        }
      }
      if (!any_open) {
        break;
      }
    }
  }

  // If cursor is on a blank separator line right before EOF or a
  // shallower/sibling heading (where ftxui-org trims trailing indent bars),
  // trim `active` to match without falsely popping on narrow-terminal clamping.
  if (!cur_is_headline && !org_view.IsEditing() && cur_vrow >= 0 &&
      cur_vrow < static_cast<int>(rows.size())) {
    const auto& crow = rows[static_cast<size_t>(cur_vrow)];
    if (crow.byte_end <= crow.byte_start && crow.media_row < 0) {
      int next_r = cur_vrow + 1;
      while (next_r < static_cast<int>(rows.size()) &&
             rows[static_cast<size_t>(next_r)].byte_end <=
                 rows[static_cast<size_t>(next_r)].byte_start &&
             rows[static_cast<size_t>(next_r)].media_row < 0) {
        ++next_r;
      }
      int trim_to = active.empty() ? 0 : active.back().level;
      if (next_r >= static_cast<int>(rows.size())) {
        trim_to = 0;
      } else {
        const int next_line = rows[static_cast<size_t>(next_r)].source_line;
        if (next_line >= 0 && next_line < line_count &&
            std::binary_search(snap.headline_lines.begin(),
                               snap.headline_lines.end(), next_line)) {
          const int next_stars = count_stars(snap.LineText(next_line));
          if (next_stars > 0) {
            trim_to = std::min(trim_to, next_stars - 1);
          }
        }
      }
      while (!active.empty() && active.back().level > trim_to) {
        active.pop_back();
      }
    }
  }

  if (active.empty()) {
    return out;
  }

  // Highlight only the vertical guide bar of the single innermost block the
  // cursor is currently inside, mapped to its compacted visual guide slot.
  const BlockRange& cur_blk = active.back();
  const int blk_bit = cur_blk.level - 1;
  const int base_bit = std::max(0, base_level - 1);
  if (blk_bit < base_bit || blk_bit >= 64) {
    return out;
  }
  const uint64_t blk_mask = uint64_t{1} << blk_bit;
  const uint64_t below_blk = (blk_bit == 0) ? uint64_t{0} : (blk_mask - 1);
  const uint64_t above_base =
      (base_bit >= 64) ? uint64_t{0} : (~uint64_t{0} << base_bit);
  const uint64_t prefix_mask = below_blk & above_base;

  const int scroll_y = std::max(0, org_view.ScrollY());
  const int end_row =
      std::min(static_cast<int>(rows.size()), scroll_y + std::max(1, vp));
  out.active_guide_masks.reserve(
      static_cast<size_t>(std::max(0, end_row - scroll_y)));
  bool any_set = false;
  for (int r = scroll_y; r < end_row; ++r) {
    const auto& row = rows[static_cast<size_t>(r)];
    uint64_t mask = 0;
    const bool present = (row.guide_present_mask & blk_mask) != 0;
    if (present && row.source_line > cur_blk.start_line &&
        row.source_line <= cur_blk.end_line) {
      const int g0 = std::popcount(row.guide_present_mask & prefix_mask);
      if (g0 < row.guide_levels && g0 < 64) {
        mask = uint64_t{1} << g0;
        any_set = true;
      }
    }
    out.active_guide_masks.push_back(mask);
  }
  if (!any_set) {
    out.active_guide_masks.clear();
  }
  return out;
}

DocViewController::DocViewController(org::OrgDocument& doc,
                                     ViewerOptions& options,
                                     DocViewHost host)
    : impl_(std::make_unique<Impl>(doc, options, std::move(host))) {}

DocViewController::~DocViewController() = default;
DocViewController::DocViewController(DocViewController&&) noexcept = default;
DocViewController& DocViewController::operator=(DocViewController&&) noexcept =
    default;

org::OrgDocument& DocViewController::Doc() noexcept { return impl_->doc; }
const org::OrgDocument& DocViewController::Doc() const noexcept {
  return impl_->doc;
}
ViewerOptions& DocViewController::Options() noexcept { return impl_->options; }
const ViewerOptions& DocViewController::Options() const noexcept {
  return impl_->options;
}
ftxui_org::OrgViewModel& DocViewController::ViewModel() noexcept {
  return impl_->org_view;
}
const ftxui_org::OrgViewModel& DocViewController::ViewModel() const noexcept {
  return impl_->org_view;
}
ftxui::Component DocViewController::ViewComponent() const {
  return impl_->org_component;
}
org::DocHistory& DocViewController::History() noexcept {
  return impl_->doc_history;
}

std::filesystem::path DocViewController::SessionDir() const {
  return impl_->SessionDir();
}
std::filesystem::path DocViewController::EffectiveCwd() const {
  return impl_->EffectiveCwd();
}
uint64_t DocViewController::DocRevision() const noexcept {
  return impl_->doc_revision;
}
void DocViewController::BumpRevision() noexcept { ++impl_->doc_revision; }

bool DocViewController::Dirty() const noexcept { return impl_->dirty; }
void DocViewController::SetDirty(bool v) noexcept { impl_->dirty = v; }
void DocViewController::SyncDirtyWithDisk() noexcept {
  impl_->dirty = (impl_->doc.raw_source != impl_->last_clean_disk_content);
}
bool DocViewController::ExternalConflict() const noexcept {
  return impl_->external_conflict;
}
void DocViewController::SetExternalConflict(bool v) noexcept {
  impl_->external_conflict = v;
}
const std::string& DocViewController::LastDiskContent() const noexcept {
  return impl_->last_disk_content;
}
void DocViewController::SetLastDiskContent(std::string raw_disk_content,
                                           std::string clean_disk_content) {
  impl_->last_disk_content = std::move(raw_disk_content);
  impl_->last_clean_disk_content =
      clean_disk_content.empty()
          ? org::ExtractUndoTreeDrawer(impl_->last_disk_content).clean_source
          : std::move(clean_disk_content);
}

bool DocViewController::EditMode() const noexcept { return impl_->edit_mode; }
void DocViewController::SetEditMode(bool v) noexcept { impl_->edit_mode = v; }
int DocViewController::EditModeCol() const noexcept {
  return impl_->edit_mode_col;
}
void DocViewController::SetEditModeCol(int col) noexcept {
  impl_->edit_mode_col = col;
}

bool DocViewController::ThreadMode() const noexcept {
  return impl_->thread_mode;
}
const std::string& DocViewController::ThreadRootTarget() const noexcept {
  return impl_->thread_root_target;
}
void DocViewController::SetThreadMode(bool enabled, std::string target) {
  impl_->thread_mode = enabled;
  impl_->thread_root_target = std::move(target);
}

const std::string& DocViewController::NarrowRootId() const noexcept {
  return impl_->narrow_root_id;
}
void DocViewController::ClearNarrow() noexcept {
  impl_->narrow_root_id.clear();
  impl_->saved_folded_outside_narrow.clear();
}

bool DocViewController::FilterActive() const noexcept {
  return impl_->filter_active;
}
const std::string& DocViewController::FilterQuery() const noexcept {
  return impl_->filter_query;
}
int DocViewController::FilterIdx() const noexcept { return impl_->filter_idx; }
const std::vector<std::string>& DocViewController::FilterMatchIds()
    const noexcept {
  return impl_->filter_match_ids;
}

const std::string& DocViewController::SearchQuery() const noexcept {
  return impl_->search_query;
}
const std::vector<uint32_t>& DocViewController::SearchHits() const noexcept {
  return impl_->search_hits;
}
int DocViewController::SearchIdx() const noexcept { return impl_->search_idx; }

std::vector<std::string>& DocViewController::MarkedIds() noexcept {
  return impl_->marked_ids;
}
const std::vector<std::string>& DocViewController::MarkedIds() const noexcept {
  return impl_->marked_ids;
}

bool DocViewController::ShowProperties() const noexcept {
  return impl_->show_properties;
}
bool DocViewController::ShowThinking() const noexcept {
  return impl_->show_thinking;
}
void DocViewController::ToggleProperties() {
  impl_->show_properties = !impl_->show_properties;
  impl_->org_view.SetPropertiesFolded(!impl_->show_properties);
}
void DocViewController::ToggleThinking() {
  impl_->show_thinking = !impl_->show_thinking;
  impl_->org_view.SetDrawerFolded("THINKING", !impl_->show_thinking);
}

std::string& DocViewController::InternalClipboard() noexcept {
  return impl_->internal_clipboard;
}

const std::vector<SourceSegment>& DocViewController::Segments() const noexcept {
  return impl_->segments;
}
const SourceSegment* DocViewController::FindSegment(std::string_view id) const {
  return impl_->FindSegment(id);
}

std::unordered_set<std::string> DocViewController::SnapshotFoldedNodeIds()
    const {
  return impl_->SnapshotFoldedNodeIds();
}
std::unordered_set<std::string> DocViewController::SnapshotBodyFoldedNodeIds()
    const {
  return impl_->SnapshotBodyFoldedNodeIds();
}
std::vector<org::InnerFoldState> DocViewController::SnapshotInnerFolds() const {
  return impl_->SnapshotInnerFolds();
}
void DocViewController::ApplyFoldSets(
    const std::unordered_set<std::string>& folded_ids,
    const std::unordered_set<std::string>& body_folded_ids) {
  impl_->ApplyFoldSets(folded_ids, body_folded_ids);
}
void DocViewController::RestoreInnerFolds(
    const std::vector<org::InnerFoldState>& states,
    std::string_view skip_node_id) {
  impl_->RestoreInnerFolds(states, skip_node_id);
}
void DocViewController::RefreshReadonlyHeadlines() {
  impl_->RefreshReadonlyHeadlines();
  impl_->RefreshErrorLines();
}
void DocViewController::LoadIntoView(
    bool use_initial_collapsed,
    const std::unordered_set<std::string>& preserve_folded) {
  impl_->LoadIntoView(use_initial_collapsed, preserve_folded);
}

bool DocViewController::ApplyAssistantLiveUpdate(
    const std::string& assistant_node_id,
    size_t old_len,
    const std::string& formatted,
    std::ptrdiff_t delta) {
  impl_->dirty = true;
  size_t seg_idx = impl_->segments.size();
  for (size_t si = 0; si < impl_->segments.size(); ++si) {
    if (impl_->segments[si].node_id == assistant_node_id) {
      seg_idx = si;
      break;
    }
  }
  const auto& before_src = impl_->org_view.Snapshot().source;
  const bool can_patch =
      !impl_->filter_active && seg_idx < impl_->segments.size() &&
      impl_->segments[seg_idx].length == old_len &&
      impl_->segments[seg_idx].view_start + old_len <= before_src.size();
  if (!can_patch) {
    const auto anchor = impl_->CaptureCursorAnchor();
    const auto folded = impl_->SnapshotFoldedNodeIds();
    impl_->LoadIntoView(false, folded);
    impl_->RestoreCursorAnchor(anchor);
    return true;
  }
  const size_t view_start = impl_->segments[seg_idx].view_start;
  const std::string_view old_sv =
      std::string_view(before_src).substr(view_start, old_len);
  const std::string_view new_sv(formatted);

  // Trim exact UTF-8-safe common prefix & suffix so tree-sitter and
  // OrgViewModel::ReplaceRange only see the tiny appended tail rather than
  // re-lexing and re-wrapping the whole assistant node on every stream chunk.
  const auto is_utf8_cont = [](char c) noexcept {
    return (static_cast<unsigned char>(c) & 0xC0) == 0x80;
  };
  const size_t min_len = std::min(old_sv.size(), new_sv.size());
  size_t pref = 0;
  while (pref < min_len && old_sv[pref] == new_sv[pref]) {
    ++pref;
  }
  if (pref == old_sv.size() && pref == new_sv.size()) {
    return true;
  }
  while (pref > 0 &&
         ((pref < old_sv.size() && is_utf8_cont(old_sv[pref])) ||
          (pref < new_sv.size() && is_utf8_cont(new_sv[pref])))) {
    --pref;
  }
  size_t suff = 0;
  const size_t max_suff = min_len - pref;
  while (suff < max_suff && old_sv[old_sv.size() - 1 - suff] ==
                                new_sv[new_sv.size() - 1 - suff]) {
    ++suff;
  }
  while (suff > 0 && (is_utf8_cont(old_sv[old_sv.size() - suff]) ||
                      is_utf8_cont(new_sv[new_sv.size() - suff]))) {
    --suff;
  }

  const int cw = impl_->ContentWidth();
  const int vp = impl_->PaneRows();
  const size_t old_doc_end = impl_->segments[seg_idx].doc_start + old_len;
  const size_t old_view_end = view_start + impl_->segments[seg_idx].length;
  const int head_line =
      impl_->org_view.LineForByte(static_cast<uint32_t>(view_start));
  const auto vis_before = impl_->org_view.FindVisibleRowForLine(head_line, cw);
  const int old_scroll = impl_->org_view.ScrollY();
  const int old_total = (vis_before && vis_before->visual_row < old_scroll)
                            ? impl_->org_view.TotalVisualRows(cw)
                            : 0;

  impl_->segments[seg_idx].length = formatted.size();
  if (delta != 0) {
    for (size_t sj = 0; sj < impl_->segments.size(); ++sj) {
      if (sj == seg_idx) continue;
      if (impl_->segments[sj].view_start >= old_view_end) {
        impl_->segments[sj].view_start = static_cast<size_t>(
            static_cast<std::ptrdiff_t>(impl_->segments[sj].view_start) +
            delta);
      }
      if (impl_->segments[sj].doc_start >= old_doc_end) {
        impl_->segments[sj].doc_start = static_cast<size_t>(
            static_cast<std::ptrdiff_t>(impl_->segments[sj].doc_start) + delta);
      }
    }
  }

  bool props_folded = !impl_->show_properties;
  bool thinking_folded = !impl_->show_thinking;
  size_t before_hl_count = 0;
  {
    const auto& before_snap = impl_->org_view.Snapshot();
    before_hl_count = before_snap.headline_lines.size();
    for (const auto& f : before_snap.folds) {
      if (f.start_line < 0 || f.start_line >= before_snap.LineCount()) continue;
      const size_t b =
          before_snap.line_starts[static_cast<size_t>(f.start_line)];
      if (b < view_start || b >= view_start + old_len) continue;
      if (f.kind == ftxui_org::FoldKind::PropertyDrawer) {
        props_folded = impl_->org_view.IsLineFolded(f.start_line);
      } else if (f.kind == ftxui_org::FoldKind::Drawer &&
                 util::EqualsIgnoreCaseAscii(f.name, "THINKING")) {
        thinking_folded = impl_->org_view.IsLineFolded(f.start_line);
      }
    }
  }

  const uint32_t patch_start = static_cast<uint32_t>(view_start + pref);
  const uint32_t patch_old_end =
      static_cast<uint32_t>(view_start + old_len - suff);
  const std::string_view patch_rep =
      new_sv.substr(pref, new_sv.size() - pref - suff);
  impl_->org_view.ReplaceRange(patch_start, patch_old_end, patch_rep);

  {
    const auto& snap = impl_->org_view.Snapshot();
    if (snap.headline_lines.size() != before_hl_count) {
      impl_->RefreshReadonlyHeadlines();
    }
    if (const auto* an = impl_->doc.Find(assistant_node_id);
        an && an->status == org::NodeStatus::Error) {
      impl_->RefreshErrorLines();
    }
    for (const auto& f : snap.folds) {
      if (f.start_line < 0 || f.start_line >= snap.LineCount()) continue;
      const size_t b = snap.line_starts[static_cast<size_t>(f.start_line)];
      if (b < view_start || b >= view_start + formatted.size()) continue;
      if (f.kind == ftxui_org::FoldKind::PropertyDrawer) {
        impl_->org_view.SetLineFolded(f.start_line, props_folded);
      } else if (f.kind == ftxui_org::FoldKind::Drawer &&
                 util::EqualsIgnoreCaseAscii(f.name, "THINKING")) {
        impl_->org_view.SetLineFolded(f.start_line, thinking_folded);
      }
    }
  }
  if (vis_before && vis_before->visual_row < old_scroll) {
    const int new_total = impl_->org_view.TotalVisualRows(cw);
    impl_->org_view.SetScrollY(old_scroll + (new_total - old_total), cw, vp);
  }
  return true;
}

void DocViewController::MaybePromptCreateCwd(const std::string& prev_cwd_raw) {
  impl_->MaybePromptCreateCwd(prev_cwd_raw);
}

bool DocViewController::SaveDocument(bool force) {
  if (impl_->options.file_path.empty()) {
    impl_->SetNote(impl_->TrKey(TextKey::NoteNoFilePath));
    return false;
  }
  // Ensure doc_history tracks any unrecorded mutation before serializing so
  // saved_id_ always points to the exact bytes written to disk.
  if (impl_->doc_history.CurrentSource() != impl_->doc.raw_source) {
    impl_->doc_history.CommitEdit(
        impl_->doc_history.CurrentSource(), std::nullopt, impl_->doc.raw_source,
        impl_->CaptureViewCursorState(), org::EditKind::Other, "sync");
  }
  std::string disk_bytes = impl_->doc.raw_source;
  std::string next_blob;
  bool serialize_failed = false;
  if (impl_->doc_history.NodeCount() > 1 ||
      !impl_->doc_history.Registers().empty()) {
    const std::optional<org::UndoNodeId> next_saved =
        impl_->doc_history.CurrentId();
    if (auto b64 = impl_->doc_history.SaveToCompressedBase64(
            impl_->options.file_path, next_saved);
        b64) {
      next_blob = std::move(*b64);
      disk_bytes = org::EmbedUndoTreeDrawer(impl_->doc.raw_source, next_blob);
    } else {
      serialize_failed = true;
      util::Log().error("failed to serialize :ORGNESS_UNDO_TREE:: {}",
                        b64.error());
      // Preserve any previously embedded drawer instead of silently wiping it.
      if (!impl_->doc.embedded_undo_tree_blob.empty()) {
        next_blob = impl_->doc.embedded_undo_tree_blob;
        disk_bytes =
            org::EmbedUndoTreeDrawer(impl_->doc.raw_source, next_blob);
      }
    }
  }
  const auto res =
      org::SaveOrgAtomic(impl_->options.file_path, disk_bytes,
                         impl_->last_disk_content, force);
  if (res.status == org::SaveStatus::Ok) {
    impl_->last_disk_content = std::move(disk_bytes);
    impl_->last_clean_disk_content = impl_->doc.raw_source;
    impl_->doc.embedded_undo_tree_blob = std::move(next_blob);
    impl_->doc.raw_disk_source = impl_->last_disk_content;
    impl_->dirty = false;
    impl_->history_dirty = serialize_failed;
    impl_->external_conflict = false;
    impl_->doc_history.MarkSaved(impl_->doc.raw_source);
    if (!serialize_failed && !impl_->migrated_legacy_undo_path.empty()) {
      std::error_code rm_ec;
      std::filesystem::remove(impl_->migrated_legacy_undo_path, rm_ec);
      impl_->migrated_legacy_undo_path.clear();
    }
    impl_->SetNote(impl_->TrKey(TextKey::NoteSaved));
    return true;
  }
  if (res.status == org::SaveStatus::ExternalConflict) {
    impl_->external_conflict = true;
    impl_->SetNote({});
    return false;
  }
  impl_->SetNote(res.error);
  return false;
}

bool DocViewController::SwitchSessionFile(
    const std::filesystem::path& next_path,
    const std::string& jump_id,
    bool blocked_by_active_work) {
  if (blocked_by_active_work) {
    impl_->SetNote(impl_->TrKey(TextKey::NoteCancelRunningLlm));
    return false;
  }
  impl_->CommitInlineEdit();
  impl_->edit_mode = false;
  if (impl_->dirty && !impl_->options.file_path.empty()) {
    if (!SaveDocument(/*force=*/false)) {
      return false;
    }
  } else {
    impl_->SavePersistentUndoTree();
  }
  auto parsed = org::ParseOrgFile(next_path);
  if (!parsed.document.has_value()) {
    impl_->SetNote(TruncateDisplayCols(parsed.error, 80));
    return false;
  }
  impl_->doc = std::move(*parsed.document);
  impl_->options.file_path = next_path;
  impl_->options.display_name = next_path.filename().string();
  if (impl_->options.display_name.empty()) {
    impl_->options.display_name = next_path.string();
  }
  impl_->last_disk_content = impl_->doc.raw_disk_source.empty()
                                 ? impl_->doc.raw_source
                                 : impl_->doc.raw_disk_source;
  impl_->last_clean_disk_content = impl_->doc.raw_source;
  impl_->dirty = false;
  impl_->history_dirty = false;
  impl_->migrated_legacy_undo_path.clear();
  impl_->external_conflict = false;
  impl_->doc_history = org::DocHistory{};
  impl_->parsed_doc_cache.clear();
  impl_->marked_ids.clear();
  impl_->jump_history.clear();
  impl_->thread_mode = false;
  impl_->thread_root_target.clear();
  impl_->narrow_root_id.clear();
  impl_->saved_folded_outside_narrow.clear();
  impl_->filter_active = false;
  impl_->filter_query.clear();
  impl_->filter_match_ids.clear();
  impl_->filter_idx = -1;
  impl_->saved_folded_before_filter.clear();
  impl_->saved_body_folded_before_filter.clear();
  impl_->org_view.ClearHighlightedLines();
  impl_->org_view.ClearBodyFoldedLines();
  impl_->ClearSearchState();
  impl_->completion_cached_cwd.clear();
  impl_->completion_cached_files.clear();

  // Fix: re-anchor inline media manager base directory to the newly opened file.
  if (impl_->host.on_session_dir_changed) {
    impl_->host.on_session_dir_changed(next_path.parent_path());
  }

  if (org::SkipOverdueSchedules(impl_->doc, std::chrono::system_clock::now()) >
      0) {
    impl_->dirty = true;
  }
  if (org::RecoverStaleRunningNodes(impl_->doc) > 0) {
    impl_->dirty = true;
  }
  impl_->LoadIntoView(/*use_initial_collapsed=*/true, {});
  if (!jump_id.empty() && impl_->doc.Find(jump_id)) {
    impl_->JumpToNodeTop(jump_id);
  } else {
    impl_->org_view.JumpTop();
  }
  impl_->LoadPersistentUndoTree();
  const std::string title(
      impl_->doc.GetFileKeyword("TITLE").value_or(impl_->options.display_name));
  RecordRecentSession(impl_->options.file_path, title,
                      impl_->EffectiveCwd().string());
  impl_->SetNote(impl_->TrKey(TextKey::NoteSessionSwitchedPrefix) +
                 impl_->options.display_name);
  return true;
}

}  // namespace orgness::ui
