#include "org/doc_history.hpp"

#include "util/atomic_fs.hpp"
#include "util/checkpoints.hpp"
#include "util/codec.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <sys/stat.h>

namespace orgness::org {

namespace {

namespace fs = std::filesystem;

constexpr int kUndoTreeSchemaVersion = 1;
constexpr std::string_view kUndoDrawerOpen = ":ORGNESS_UNDO_TREE:";
constexpr std::string_view kUndoDrawerMagic = "v1 zstd+base64";
constexpr std::string_view kUndoDrawerClose = ":END:";
constexpr size_t kMaxUndoJsonBytes = 64 * 1024 * 1024;

fs::path CanonicalizeForKey(const fs::path& p) {
  std::error_code ec;
  fs::path c = fs::weakly_canonical(p, ec);
  if (ec || c.empty()) {
    c = p.lexically_normal();
  }
  return c;
}

bool IsHeadingLine(std::string_view line) noexcept {
  size_t stars = 0;
  while (stars < line.size() && line[stars] == '*') {
    ++stars;
  }
  return stars > 0 && stars < line.size() && line[stars] == ' ';
}

void UpdatePreambleBlockState(std::string_view trimmed,
                              std::string& open_block_kind) {
  static constexpr std::string_view kBegin = "#+BEGIN_";
  static constexpr std::string_view kEnd = "#+END_";
  if (open_block_kind.empty()) {
    if (trimmed.size() > kBegin.size() &&
        util::StartsWithIgnoreCaseAscii(trimmed, kBegin)) {
      size_t k_end = kBegin.size();
      while (k_end < trimmed.size() && !util::IsAsciiHorizSpace(trimmed[k_end])) {
        ++k_end;
      }
      open_block_kind = util::ToUpperAscii(
          trimmed.substr(kBegin.size(), k_end - kBegin.size()));
    }
    return;
  }
  if (trimmed.size() >= kEnd.size() + open_block_kind.size() &&
      util::StartsWithIgnoreCaseAscii(trimmed, kEnd) &&
      util::EqualsIgnoreCaseAscii(
          trimmed.substr(kEnd.size(), open_block_kind.size()),
          open_block_kind) &&
      util::TrimRightWs(trimmed.substr(kEnd.size() + open_block_kind.size()))
          .empty()) {
    open_block_kind.clear();
  }
}

size_t FirstPreambleHeadingOffset(std::string_view src) noexcept {
  std::string open_block_kind;
  size_t pos = 0;
  while (pos < src.size()) {
    const size_t nl = src.find('\n', pos);
    const size_t line_end = (nl == std::string_view::npos) ? src.size() : nl;
    const std::string_view line = src.substr(pos, line_end - pos);
    const std::string_view trimmed = util::TrimAllWs(line);
    if (open_block_kind.empty() && IsHeadingLine(line)) {
      return pos;
    }
    UpdatePreambleBlockState(trimmed, open_block_kind);
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return std::string_view::npos;
}

nlohmann::json EncodeJsonBytes(std::string_view raw) {
  if (util::SanitizeUtf8(raw) == raw) {
    return std::string(raw);
  }
  return nlohmann::json{{"$b64", util::Base64Encode(raw)}};
}

bool DecodeJsonBytes(const nlohmann::json& j, std::string& out) {
  if (j.is_string()) {
    out = j.get<std::string>();
    return true;
  }
  if (j.is_object() && j.contains("$b64") && j["$b64"].is_string()) {
    auto dec = util::Base64Decode(j["$b64"].get_ref<const std::string&>());
    if (!dec) {
      return false;
    }
    out = std::move(*dec);
    return true;
  }
  return false;
}

template <typename UnsignedT>
bool ReadUnsignedField(const nlohmann::json& obj,
                       const char* key,
                       UnsignedT default_val,
                       UnsignedT& out) {
  if (!obj.contains(key)) {
    out = default_val;
    return true;
  }
  const auto& v = obj[key];
  if (!v.is_number_unsigned()) {
    return false;
  }
  const uint64_t raw = v.get<uint64_t>();
  if (raw > static_cast<uint64_t>(std::numeric_limits<UnsignedT>::max())) {
    return false;
  }
  out = static_cast<UnsignedT>(raw);
  return true;
}

std::string FormatUndoTreeDrawer(std::string_view base64_payload) {
  std::string out;
  out.reserve(base64_payload.size() + base64_payload.size() / 76 + 64);
  out += kUndoDrawerOpen;
  out.push_back('\n');
  out += kUndoDrawerMagic;
  out.push_back('\n');
  out += util::WrapFixedWidth(base64_payload, 76);
  out.push_back('\n');
  out += kUndoDrawerClose;
  return out;
}

nlohmann::json SerializePatch(const util::TextPatch& patch) {
  nlohmann::json hunks = nlohmann::json::array();
  for (const auto& h : patch.hunks) {
    hunks.push_back({
        {"old_offset", h.old_offset},
        {"new_offset", h.new_offset},
        {"removed", EncodeJsonBytes(h.removed)},
        {"inserted", EncodeJsonBytes(h.inserted)},
    });
  }
  return {
      {"removed_lines", patch.removed_lines},
      {"added_lines", patch.added_lines},
      {"hunks", std::move(hunks)},
  };
}

bool DeserializePatch(const nlohmann::json& j, util::TextPatch& out) {
  out = {};
  if (j.is_null()) {
    return true;
  }
  if (!j.is_object()) {
    return false;
  }
  if (!ReadUnsignedField(j, "removed_lines", size_t{0}, out.removed_lines) ||
      !ReadUnsignedField(j, "added_lines", size_t{0}, out.added_lines)) {
    return false;
  }
  if (j.contains("hunks")) {
    if (!j["hunks"].is_array()) {
      return false;
    }
    out.hunks.reserve(j["hunks"].size());
    for (const auto& hj : j["hunks"]) {
      if (!hj.is_object() || !hj.contains("old_offset") ||
          !hj.contains("new_offset") || !hj.contains("removed") ||
          !hj.contains("inserted")) {
        return false;
      }
      util::PatchHunk h;
      if (!ReadUnsignedField(hj, "old_offset", size_t{0}, h.old_offset) ||
          !ReadUnsignedField(hj, "new_offset", size_t{0}, h.new_offset) ||
          !DecodeJsonBytes(hj["removed"], h.removed) ||
          !DecodeJsonBytes(hj["inserted"], h.inserted)) {
        return false;
      }
      out.hunks.push_back(std::move(h));
    }
  }
  return true;
}

ExtractedUndoDrawer ExtractOneUndoTreeDrawer(std::string_view raw_content) {
  ExtractedUndoDrawer out;
  const size_t heading_pos = FirstPreambleHeadingOffset(raw_content);
  const size_t limit =
      (heading_pos == std::string_view::npos) ? raw_content.size() : heading_pos;

  std::string open_block_kind;
  size_t pos = 0;
  while (pos < limit) {
    const size_t nl = raw_content.find('\n', pos);
    const size_t line_end =
        (nl == std::string_view::npos || nl > limit) ? limit : nl;
    const std::string_view line = raw_content.substr(pos, line_end - pos);
    const std::string_view trimmed = util::TrimAllWs(line);

    if (open_block_kind.empty() &&
        util::EqualsIgnoreCaseAscii(trimmed, kUndoDrawerOpen) &&
        nl != std::string_view::npos && nl + 1 < limit) {
      const size_t magic_start = nl + 1;
      const size_t magic_nl = raw_content.find('\n', magic_start);
      const size_t magic_end =
          (magic_nl == std::string_view::npos || magic_nl > limit) ? limit
                                                                   : magic_nl;
      const std::string_view magic_trimmed = util::TrimAllWs(
          raw_content.substr(magic_start, magic_end - magic_start));
      if (util::EqualsIgnoreCaseAscii(magic_trimmed, kUndoDrawerMagic) &&
          magic_nl != std::string_view::npos && magic_nl + 1 < limit) {
        std::string payload;
        size_t scan = magic_nl + 1;
        bool closed = false;
        size_t close_end = limit;
        while (scan < limit) {
          const size_t snl = raw_content.find('\n', scan);
          const size_t s_end =
              (snl == std::string_view::npos || snl > limit) ? limit : snl;
          const std::string_view s_trimmed =
              util::TrimAllWs(raw_content.substr(scan, s_end - scan));
          if (util::EqualsIgnoreCaseAscii(s_trimmed, kUndoDrawerClose)) {
            closed = true;
            close_end = s_end;
            break;
          }
          payload.append(s_trimmed);
          if (snl == std::string_view::npos || snl >= limit) {
            break;
          }
          scan = snl + 1;
        }
        if (closed) {
          size_t remove_end = close_end;
          if (remove_end < raw_content.size() &&
              raw_content[remove_end] == '\n') {
            ++remove_end;
            auto consume_blank_line_len = [&](size_t off) -> size_t {
              if (off < raw_content.size() && raw_content[off] == '\n') {
                return 1;
              }
              if (off + 1 < raw_content.size() && raw_content[off] == '\r' &&
                  raw_content[off + 1] == '\n') {
                return 2;
              }
              return 0;
            };
            const bool before_had_blank =
                (pos >= 2 && raw_content[pos - 1] == '\n' &&
                 (raw_content[pos - 2] == '\n' ||
                  (pos >= 3 && raw_content[pos - 2] == '\r' &&
                   raw_content[pos - 3] == '\n')));
            const size_t next_blank_len = consume_blank_line_len(remove_end);
            const bool at_start_before_heading =
                (pos == 0 && heading_pos != std::string_view::npos &&
                 next_blank_len > 0 && remove_end + next_blank_len == heading_pos);
            if ((before_had_blank || at_start_before_heading) &&
                next_blank_len > 0) {
              remove_end += next_blank_len;
            }
          }
          out.clean_source.reserve(raw_content.size() - (remove_end - pos));
          out.clean_source.append(raw_content.substr(0, pos));
          out.clean_source.append(raw_content.substr(remove_end));
          out.base64_payload = std::move(payload);
          out.found = true;
          return out;
        }
      }
    }

    UpdatePreambleBlockState(trimmed, open_block_kind);
    if (nl == std::string_view::npos || nl >= limit) {
      break;
    }
    pos = nl + 1;
  }

  out.clean_source.assign(raw_content);
  out.found = false;
  return out;
}

}  // namespace

ExtractedUndoDrawer ExtractUndoTreeDrawer(std::string_view raw_content) {
  ExtractedUndoDrawer first = ExtractOneUndoTreeDrawer(raw_content);
  if (!first.found) {
    return first;
  }
  // Strip any duplicate preamble drawers (e.g. left behind by a git merge) so
  // they never leak into clean_source / TUI / LLM context.
  for (int guard = 0; guard < 16; ++guard) {
    ExtractedUndoDrawer extra = ExtractOneUndoTreeDrawer(first.clean_source);
    if (!extra.found) {
      break;
    }
    first.clean_source = std::move(extra.clean_source);
  }
  return first;
}

std::string EmbedUndoTreeDrawer(std::string_view clean_source,
                                std::string_view base64_payload) {
  const std::string clean = ExtractUndoTreeDrawer(clean_source).clean_source;
  if (base64_payload.empty()) {
    return clean;
  }
  const std::string drawer = FormatUndoTreeDrawer(base64_payload);
  const size_t h = FirstPreambleHeadingOffset(clean);

  std::string out;
  out.reserve(clean.size() + drawer.size() + 4);
  if (h == 0) {
    out += drawer;
    out += "\n\n";
    out += clean;
  } else if (h != std::string_view::npos) {
    const std::string_view before(clean.data(), h);
    const std::string_view after(clean.data() + h, clean.size() - h);
    out.append(before);
    out += drawer;
    if (before.size() >= 2 && before[before.size() - 2] == '\n') {
      out += "\n\n";
    } else {
      out.push_back('\n');
    }
    out.append(after);
  } else if (clean.empty()) {
    out += drawer;
    out.push_back('\n');
  } else if (clean.back() == '\n') {
    out += clean;
    out += drawer;
    out.push_back('\n');
  } else {
    out += drawer;
    out.push_back('\n');
    out += clean;
  }
  return out;
}

fs::path DocHistory::DefaultUndoTreeDir() {
  if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg && xdg[0] != '\0') {
    return fs::path(xdg) / "orgness" / "undo-tree";
  }
  if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
    return fs::path(home) / ".local" / "state" / "orgness" / "undo-tree";
  }
  return fs::path(".orgness-undo-tree");
}

fs::path DocHistory::UndoTreeFilePathFor(const fs::path& org_path,
                                         const fs::path& state_dir) {
  if (org_path.empty()) {
    return {};
  }
  const fs::path base_dir =
      state_dir.empty() ? DefaultUndoTreeDir() : state_dir;
  const std::string key = CanonicalizeForKey(org_path).string();
  return base_dir / (util::Sha256Hex(key) + ".json");
}

std::expected<std::string, std::string> DocHistory::SerializeToJson(
    const fs::path& org_path,
    std::optional<UndoNodeId> override_saved_id) const {
  if (Empty()) {
    return std::unexpected("empty undo-tree");
  }

  std::vector<UndoNodeId> sorted_ids;
  sorted_ids.reserve(nodes_.size());
  for (const auto& [id, n] : nodes_) {
    (void)n;
    sorted_ids.push_back(id);
  }
  std::sort(sorted_ids.begin(), sorted_ids.end());

  nlohmann::json nodes_arr = nlohmann::json::array();
  for (UndoNodeId id : sorted_ids) {
    const auto& n = nodes_.at(id);
    nlohmann::json nj = {
        {"id", n.id},
        {"parent_id", n.parent_id},
        {"children", n.children},
        {"active_branch", n.active_branch},
        {"timestamp_unix", n.timestamp_unix},
        {"kind", std::string(EditKindKey(n.kind))},
        {"label", util::SanitizeUtf8(n.label)},
        {"content_sha256", n.content_sha256},
        {"content_bytes", n.content_bytes},
        {"lines_added", n.lines_added},
        {"lines_removed", n.lines_removed},
    };
    if (n.keyframe_source.has_value()) {
      nj["keyframe_source"] = EncodeJsonBytes(*n.keyframe_source);
    }
    if (n.parent_id != kInvalidUndoNodeId) {
      nj["patch_from_parent"] = SerializePatch(n.patch_from_parent);
    }
    if (n.view_state.has_value()) {
      nj["cursor_node_id"] = util::SanitizeUtf8(n.view_state->cursor_node_id);
      nj["cursor_rel_line"] = n.view_state->cursor_rel_line;
    }
    nodes_arr.push_back(std::move(nj));
  }

  nlohmann::json reg_obj = nlohmann::json::object();
  for (const auto& [k, nid] : registers_) {
    reg_obj[std::string(1, k)] = nid;
  }

  const UndoNodeId eff_saved = override_saved_id.value_or(saved_id_);
  nlohmann::json root_obj = {
      {"version", kUndoTreeSchemaVersion},
      {"file_path",
       org_path.empty()
           ? std::string{}
           : util::SanitizeUtf8(CanonicalizeForKey(org_path).string())},
      {"next_id", next_id_},
      {"root_id", root_id_},
      {"current_id", current_id_},
      {"saved_id", eff_saved},
      {"registers", std::move(reg_obj)},
      {"nodes", std::move(nodes_arr)},
  };

  try {
    return root_obj.dump();
  } catch (const std::exception& e) {
    return std::unexpected(std::string("failed to serialize undo-tree: ") +
                           e.what());
  }
}

std::expected<UndoLoadOutcome, std::string> DocHistory::LoadFromJson(
    std::string_view json_text,
    std::string_view current_disk_source) {
  try {
    const nlohmann::json j = nlohmann::json::parse(json_text);
    if (!j.is_object() || !j.contains("version") ||
        !j["version"].is_number_integer() ||
        j["version"].get<int64_t>() != kUndoTreeSchemaVersion ||
        !j.contains("nodes") || !j["nodes"].is_array() || j["nodes"].empty()) {
      return std::unexpected("unsupported or empty undo-tree schema");
    }

    const size_t max_allowed_nodes =
        std::max<size_t>(max_nodes_, 1) + 64;
    if (j["nodes"].size() > max_allowed_nodes) {
      return std::unexpected("undo-tree exceeds node capacity limit");
    }

    DocHistory loaded(max_nodes_, max_bytes_);
    if (!ReadUnsignedField(j, "root_id", kInvalidUndoNodeId, loaded.root_id_) ||
        !ReadUnsignedField(j, "current_id", kInvalidUndoNodeId,
                           loaded.current_id_) ||
        !ReadUnsignedField(j, "saved_id", kInvalidUndoNodeId,
                           loaded.saved_id_) ||
        !ReadUnsignedField(j, "next_id", UndoNodeId{1}, loaded.next_id_)) {
      return std::unexpected("malformed header fields in undo-tree");
    }

    UndoNodeId max_seen_id = 0;
    for (const auto& nj : j["nodes"]) {
      if (!nj.is_object() || !nj.contains("id")) {
        return std::unexpected("malformed undo node");
      }
      UndoNode n;
      if (!ReadUnsignedField(nj, "id", kInvalidUndoNodeId, n.id) ||
          n.id == kInvalidUndoNodeId ||
          n.id == std::numeric_limits<UndoNodeId>::max() ||
          loaded.nodes_.contains(n.id)) {
        return std::unexpected("invalid or duplicate undo node id");
      }
      max_seen_id = std::max(max_seen_id, n.id);
      if (!ReadUnsignedField(nj, "parent_id", kInvalidUndoNodeId,
                             n.parent_id)) {
        return std::unexpected("malformed parent_id in undo node");
      }
      if (nj.contains("children")) {
        if (!nj["children"].is_array()) {
          return std::unexpected("malformed children array in undo node");
        }
        n.children.reserve(nj["children"].size());
        for (const auto& cj : nj["children"]) {
          if (!cj.is_number_unsigned()) {
            return std::unexpected("malformed child id in undo node");
          }
          n.children.push_back(cj.get<UndoNodeId>());
        }
      }
      if (!ReadUnsignedField(nj, "active_branch", size_t{0}, n.active_branch) ||
          !ReadUnsignedField(nj, "content_bytes", size_t{0}, n.content_bytes) ||
          !ReadUnsignedField(nj, "lines_added", size_t{0}, n.lines_added) ||
          !ReadUnsignedField(nj, "lines_removed", size_t{0}, n.lines_removed)) {
        return std::unexpected("malformed numeric fields in undo node");
      }
      if (nj.contains("timestamp_unix")) {
        if (!nj["timestamp_unix"].is_number_integer()) {
          return std::unexpected("malformed timestamp_unix in undo node");
        }
        n.timestamp_unix = nj["timestamp_unix"].get<int64_t>();
      }
      if (nj.contains("kind")) {
        if (!nj["kind"].is_string()) {
          return std::unexpected("malformed kind in undo node");
        }
        n.kind = ParseEditKind(nj["kind"].get_ref<const std::string&>());
      }
      if (nj.contains("label")) {
        if (!nj["label"].is_string()) {
          return std::unexpected("malformed label in undo node");
        }
        n.label = nj["label"].get<std::string>();
      }
      if (nj.contains("content_sha256")) {
        if (!nj["content_sha256"].is_string()) {
          return std::unexpected("malformed content_sha256 in undo node");
        }
        n.content_sha256 = nj["content_sha256"].get<std::string>();
      }
      if (nj.contains("keyframe_source") && !nj["keyframe_source"].is_null()) {
        std::string kf;
        if (!DecodeJsonBytes(nj["keyframe_source"], kf)) {
          return std::unexpected("malformed keyframe_source in undo node");
        }
        n.keyframe_source = std::move(kf);
      }
      if (nj.contains("patch_from_parent")) {
        if (!DeserializePatch(nj["patch_from_parent"], n.patch_from_parent)) {
          return std::unexpected("malformed patch_from_parent in undo node");
        }
      }
      if (nj.contains("cursor_node_id") && nj["cursor_node_id"].is_string()) {
        ViewCursorState vs;
        vs.cursor_node_id = nj["cursor_node_id"].get<std::string>();
        if (nj.contains("cursor_rel_line") &&
            nj["cursor_rel_line"].is_number_integer()) {
          vs.cursor_rel_line = nj["cursor_rel_line"].get<int>();
        }
        vs.has_fold_state = false;
        n.view_state = std::move(vs);
      }
      loaded.nodes_.emplace(n.id, std::move(n));
    }
    loaded.next_id_ = std::max(loaded.next_id_, max_seen_id + 1);

    const UndoNode* root = loaded.Find(loaded.root_id_);
    if (!root || root->parent_id != kInvalidUndoNodeId ||
        !root->keyframe_source.has_value()) {
      return std::unexpected("invalid undo-tree root");
    }
    if (!loaded.Find(loaded.current_id_)) {
      loaded.current_id_ = loaded.root_id_;
    }
    if (loaded.saved_id_ != kInvalidUndoNodeId &&
        !loaded.Find(loaded.saved_id_)) {
      loaded.saved_id_ = kInvalidUndoNodeId;
    }

    // Share parent text across branching siblings via shared_ptr to prevent OOM
    // stack amplification on wide trees.
    std::unordered_set<UndoNodeId> visited;
    std::string validation_error;
    struct ValidateFrame {
      UndoNodeId id = kInvalidUndoNodeId;
      std::shared_ptr<const std::string> parent_text;
      bool is_root = false;
    };
    const size_t max_single_node_bytes =
        std::max<size_t>(max_bytes_, kMaxUndoJsonBytes);
    std::vector<ValidateFrame> stack;
    stack.push_back({loaded.root_id_, {}, true});
    while (!stack.empty()) {
      ValidateFrame frame = std::move(stack.back());
      stack.pop_back();
      if (!visited.insert(frame.id).second) {
        validation_error = "cycle detected in undo-tree";
        break;
      }
      UndoNode* n = loaded.Find(frame.id);
      if (!n) {
        validation_error = "dangling child reference in undo-tree";
        break;
      }
      std::string node_text;
      if (frame.is_root) {
        node_text = *n->keyframe_source;
      } else {
        auto applied = util::ApplyPatchForward(
            frame.parent_text ? std::string_view(*frame.parent_text)
                              : std::string_view{},
            n->patch_from_parent);
        if (!applied) {
          validation_error = "patch validation failed: " + applied.error();
          break;
        }
        node_text = std::move(*applied);
        if (n->keyframe_source.has_value() &&
            *n->keyframe_source != node_text) {
          validation_error = "keyframe text diverges from patch chain";
          break;
        }
      }
      frame.parent_text.reset();
      if (node_text.size() > max_single_node_bytes) {
        validation_error = "undo node exceeds byte size limit";
        break;
      }

      const std::string sha = util::Sha256Hex(node_text);
      if (!n->content_sha256.empty() && sha != n->content_sha256) {
        validation_error = "SHA-256 mismatch on undo node";
        break;
      }
      n->content_sha256 = sha;
      n->content_bytes = node_text.size();

      if (!n->children.empty()) {
        n->active_branch = std::min(n->active_branch, n->children.size() - 1);
        auto shared_text =
            std::make_shared<const std::string>(std::move(node_text));
        for (const UndoNodeId cid : n->children) {
          const UndoNode* ch = loaded.Find(cid);
          if (!ch || ch->parent_id != frame.id) {
            validation_error = "inconsistent parent/child link in undo-tree";
            break;
          }
          stack.push_back({cid, shared_text, false});
        }
      } else {
        n->active_branch = 0;
      }
      if (!validation_error.empty()) {
        break;
      }
    }
    if (!validation_error.empty()) {
      return std::unexpected(validation_error);
    }
    if (visited.size() != loaded.nodes_.size()) {
      return std::unexpected("disconnected nodes in undo-tree");
    }

    if (j.contains("registers") && j["registers"].is_object()) {
      for (const auto& [k, v] : j["registers"].items()) {
        if (k.size() == 1 && IsValidRegisterKey(k[0]) &&
            v.is_number_unsigned()) {
          const UndoNodeId rid = v.get<UndoNodeId>();
          if (loaded.Find(rid)) {
            loaded.registers_[k[0]] = rid;
          }
        }
      }
    }

    auto sync_active_branches_to_root = [&](UndoNodeId target) {
      UndoNodeId walk = target;
      while (const UndoNode* n = loaded.Find(walk)) {
        if (n->parent_id == kInvalidUndoNodeId) break;
        if (UndoNode* p = loaded.Find(n->parent_id)) {
          if (const auto it = std::ranges::find(p->children, walk);
              it != p->children.end()) {
            p->active_branch = static_cast<size_t>(it - p->children.begin());
          }
        }
        walk = n->parent_id;
      }
    };

    const std::string disk_sha = util::Sha256Hex(current_disk_source);
    UndoLoadOutcome outcome = UndoLoadOutcome::LoadedExact;

    if (const UndoNode* cur = loaded.Find(loaded.current_id_);
        cur && cur->content_sha256 == disk_sha) {
      loaded.current_source_.assign(current_disk_source);
      sync_active_branches_to_root(loaded.current_id_);
      outcome = UndoLoadOutcome::LoadedExact;
    } else if (const UndoNode* sav = loaded.Find(loaded.saved_id_);
               sav && sav->content_sha256 == disk_sha) {
      loaded.current_id_ = loaded.saved_id_;
      loaded.current_source_.assign(current_disk_source);
      sync_active_branches_to_root(loaded.saved_id_);
      outcome = UndoLoadOutcome::LoadedSavedWithUnsavedBranch;
    } else {
      const UndoNodeId anchor = (loaded.saved_id_ != kInvalidUndoNodeId)
                                    ? loaded.saved_id_
                                    : loaded.current_id_;
      auto anchor_src = loaded.ReconstructSource(anchor);
      if (!anchor_src) {
        return std::unexpected(anchor_src.error());
      }
      loaded.current_id_ = anchor;
      loaded.current_source_ = *anchor_src;
      const UndoNodeId ext_id = loaded.CommitEdit(
          *anchor_src, std::nullopt, std::string(current_disk_source),
          std::nullopt, EditKind::ExternalDisk, "external edit");
      loaded.saved_id_ = ext_id;
      sync_active_branches_to_root(ext_id);
      outcome = UndoLoadOutcome::LoadedWithExternalEdit;
    }

    *this = std::move(loaded);
    return outcome;
  } catch (const std::exception& e) {
    return std::unexpected(std::string("invalid undo-tree json: ") + e.what());
  }
}

std::expected<std::string, std::string> DocHistory::SaveToCompressedBase64(
    const fs::path& org_path,
    std::optional<UndoNodeId> override_saved_id) const {
  auto json = SerializeToJson(org_path, override_saved_id);
  if (!json) {
    return std::unexpected(json.error());
  }
  auto compressed = util::ZstdCompress(*json, /*compression_level=*/6);
  if (!compressed) {
    return std::unexpected(compressed.error());
  }
  return util::Base64Encode(*compressed);
}

std::expected<UndoLoadOutcome, std::string>
DocHistory::LoadFromCompressedBase64(std::string_view base64_payload,
                                     std::string_view current_clean_source) {
  auto decoded = util::Base64Decode(base64_payload);
  if (!decoded) {
    return std::unexpected(decoded.error());
  }
  auto decompressed = util::ZstdDecompress(*decoded, kMaxUndoJsonBytes);
  if (!decompressed) {
    return std::unexpected(decompressed.error());
  }
  return LoadFromJson(*decompressed, current_clean_source);
}

std::expected<void, std::string> DocHistory::SaveToFile(
    const fs::path& history_path,
    const fs::path& org_path) const {
  if (history_path.empty()) {
    return std::unexpected("empty undo-tree history path");
  }
  if (Empty()) {
    return {};
  }

  const fs::path dir = history_path.parent_path();
  if (!dir.empty()) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
      return std::unexpected("cannot create undo-tree dir: " + ec.message());
    }
    (void)::chmod(dir.c_str(), 0700);
  }

  auto payload = SerializeToJson(org_path);
  if (!payload) {
    return std::unexpected(payload.error());
  }

  auto wr = util::WriteFileAtomic(history_path, *payload,
                                  /*preserve_mode=*/false,
                                  /*private_mode=*/true);
  if (!wr) {
    return std::unexpected(wr.error().message);
  }
  return {};
}

std::expected<UndoLoadOutcome, std::string> DocHistory::LoadFromFile(
    const fs::path& history_path,
    std::string_view current_disk_source) {
  auto raw = util::ReadFileAll(history_path);
  if (!raw) {
    return std::unexpected(raw.error().message);
  }
  return LoadFromJson(*raw, current_disk_source);
}

}  // namespace orgness::org
