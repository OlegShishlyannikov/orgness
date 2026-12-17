#include "util/diff.hpp"

#include <algorithm>
#include <cstdint>
#include <sstream>
#include <utility>

namespace orgness::util {

namespace {

constexpr size_t kMaxDiffCells = 4'000'000;

std::vector<std::string_view> SplitLinesForDiff(std::string_view text) {
  std::vector<std::string_view> lines;
  if (text.empty()) {
    return lines;
  }
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? text.size() : nl;
    std::string_view line = text.substr(pos, end - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    lines.push_back(line);
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return lines;
}

struct LineChunk {
  size_t offset = 0;
  std::string_view text;
};

std::vector<LineChunk> SplitChunksKeepEol(std::string_view text) {
  std::vector<LineChunk> chunks;
  if (text.empty()) {
    return chunks;
  }
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? text.size() : (nl + 1);
    chunks.push_back({pos, text.substr(pos, end - pos)});
    pos = end;
  }
  return chunks;
}

struct DiffOp {
  char tag = ' ';  // ' ', '-', '+'
  std::string_view line;
  size_t old_no = 0;
  size_t new_no = 0;
};

std::string FormatRange(size_t start, size_t count) {
  if (count == 0) {
    return std::to_string(start > 0 ? start - 1 : 0) + ",0";
  }
  if (count == 1) {
    return std::to_string(start);
  }
  return std::to_string(start) + "," + std::to_string(count);
}

}  // namespace

DiffResult MakeUnifiedDiff(std::string_view rel_path,
                           std::string_view old_text,
                           std::string_view new_text,
                           bool is_new_file,
                           size_t context_lines) {
  DiffResult res;
  const auto old_lines = SplitLinesForDiff(old_text);
  const auto new_lines = SplitLinesForDiff(new_text);

  size_t prefix = 0;
  while (prefix < old_lines.size() && prefix < new_lines.size() &&
         old_lines[prefix] == new_lines[prefix]) {
    ++prefix;
  }
  size_t suffix = 0;
  while (suffix < old_lines.size() - prefix &&
         suffix < new_lines.size() - prefix &&
         old_lines[old_lines.size() - 1 - suffix] ==
             new_lines[new_lines.size() - 1 - suffix]) {
    ++suffix;
  }

  const size_t mid_old = old_lines.size() - prefix - suffix;
  const size_t mid_new = new_lines.size() - prefix - suffix;
  if (mid_old == 0 && mid_new == 0 && !is_new_file) {
    res.text = "(no changes)";
    return res;
  }

  std::vector<DiffOp> ops;
  ops.reserve(old_lines.size() + new_lines.size());
  for (size_t i = 0; i < prefix; ++i) {
    ops.push_back({' ', old_lines[i], i + 1, i + 1});
  }

  if (mid_old > 0 && mid_new > 0 && mid_old * mid_new <= kMaxDiffCells) {
    const size_t cols = mid_new + 1;
    std::vector<uint32_t> dp((mid_old + 1) * cols, 0);
    for (size_t i = mid_old; i-- > 0;) {
      for (size_t j = mid_new; j-- > 0;) {
        if (old_lines[prefix + i] == new_lines[prefix + j]) {
          dp[i * cols + j] = dp[(i + 1) * cols + (j + 1)] + 1;
        } else {
          dp[i * cols + j] =
              std::max(dp[(i + 1) * cols + j], dp[i * cols + (j + 1)]);
        }
      }
    }
    size_t i = 0;
    size_t j = 0;
    while (i < mid_old && j < mid_new) {
      if (old_lines[prefix + i] == new_lines[prefix + j]) {
        ops.push_back(
            {' ', old_lines[prefix + i], prefix + i + 1, prefix + j + 1});
        ++i;
        ++j;
      } else if (dp[(i + 1) * cols + j] >= dp[i * cols + (j + 1)]) {
        ops.push_back({'-', old_lines[prefix + i], prefix + i + 1, 0});
        ++res.removed;
        ++i;
      } else {
        ops.push_back({'+', new_lines[prefix + j], 0, prefix + j + 1});
        ++res.added;
        ++j;
      }
    }
    while (i < mid_old) {
      ops.push_back({'-', old_lines[prefix + i], prefix + i + 1, 0});
      ++res.removed;
      ++i;
    }
    while (j < mid_new) {
      ops.push_back({'+', new_lines[prefix + j], 0, prefix + j + 1});
      ++res.added;
      ++j;
    }
  } else {
    for (size_t i = 0; i < mid_old; ++i) {
      ops.push_back({'-', old_lines[prefix + i], prefix + i + 1, 0});
      ++res.removed;
    }
    for (size_t j = 0; j < mid_new; ++j) {
      ops.push_back({'+', new_lines[prefix + j], 0, prefix + j + 1});
      ++res.added;
    }
  }

  for (size_t k = 0; k < suffix; ++k) {
    const size_t oi = old_lines.size() - suffix + k;
    const size_t ni = new_lines.size() - suffix + k;
    ops.push_back({' ', old_lines[oi], oi + 1, ni + 1});
  }

  std::vector<std::pair<size_t, size_t>> hunks;
  for (size_t i = 0; i < ops.size(); ++i) {
    if (ops[i].tag == ' ') {
      continue;
    }
    const size_t lo = (i > context_lines) ? (i - context_lines) : 0;
    const size_t hi = std::min(ops.size(), i + context_lines + 1);
    if (!hunks.empty() && lo <= hunks.back().second) {
      hunks.back().second = std::max(hunks.back().second, hi);
    } else {
      hunks.emplace_back(lo, hi);
    }
  }

  std::ostringstream out;
  if (is_new_file) {
    out << "--- /dev/null\n";
  } else {
    out << "--- a/" << rel_path << '\n';
  }
  out << "+++ b/" << rel_path << '\n';

  for (const auto& [lo, hi] : hunks) {
    size_t old_count = 0;
    size_t new_count = 0;
    size_t old_start = 1;
    size_t new_start = 1;
    bool have_old = false;
    bool have_new = false;
    size_t prev_old = 0;
    size_t prev_new = 0;
    for (size_t p = 0; p < lo; ++p) {
      if (ops[p].tag != '+') prev_old = ops[p].old_no;
      if (ops[p].tag != '-') prev_new = ops[p].new_no;
    }
    for (size_t p = lo; p < hi; ++p) {
      if (ops[p].tag != '+') {
        if (!have_old) {
          old_start = ops[p].old_no;
          have_old = true;
        }
        ++old_count;
      }
      if (ops[p].tag != '-') {
        if (!have_new) {
          new_start = ops[p].new_no;
          have_new = true;
        }
        ++new_count;
      }
    }
    if (!have_old) old_start = prev_old + 1;
    if (!have_new) new_start = prev_new + 1;

    out << "@@ -" << FormatRange(old_start, old_count) << " +"
        << FormatRange(new_start, new_count) << " @@\n";
    for (size_t p = lo; p < hi; ++p) {
      out << ops[p].tag << ops[p].line << '\n';
    }
  }
  res.text = out.str();
  return res;
}

std::string DiffStatsSuffix(const DiffResult& d) {
  return " (+" + std::to_string(d.added) + "/-" + std::to_string(d.removed) +
         ")";
}

size_t TextPatch::ByteSize() const noexcept {
  size_t total = 0;
  for (const auto& h : hunks) {
    total += h.removed.size() + h.inserted.size() + sizeof(PatchHunk);
  }
  return total;
}

TextPatch ComputeTextPatch(std::string_view before, std::string_view after) {
  TextPatch patch;
  if (before == after) {
    return patch;
  }

  const auto old_chunks = SplitChunksKeepEol(before);
  const auto new_chunks = SplitChunksKeepEol(after);

  size_t prefix = 0;
  while (prefix < old_chunks.size() && prefix < new_chunks.size() &&
         old_chunks[prefix].text == new_chunks[prefix].text) {
    ++prefix;
  }
  size_t suffix = 0;
  while (suffix < old_chunks.size() - prefix &&
         suffix < new_chunks.size() - prefix &&
         old_chunks[old_chunks.size() - 1 - suffix].text ==
             new_chunks[new_chunks.size() - 1 - suffix].text) {
    ++suffix;
  }

  const size_t mid_old = old_chunks.size() - prefix - suffix;
  const size_t mid_new = new_chunks.size() - prefix - suffix;
  if (mid_old == 0 && mid_new == 0) {
    return patch;
  }

  const auto old_byte_at = [&](size_t idx) noexcept -> size_t {
    return idx < old_chunks.size() ? old_chunks[idx].offset : before.size();
  };
  const auto new_byte_at = [&](size_t idx) noexcept -> size_t {
    return idx < new_chunks.size() ? new_chunks[idx].offset : after.size();
  };

  if (mid_old > 0 && mid_new > 0 && mid_old * mid_new <= kMaxDiffCells) {
    const size_t cols = mid_new + 1;
    std::vector<uint32_t> dp((mid_old + 1) * cols, 0);
    for (size_t i = mid_old; i-- > 0;) {
      for (size_t j = mid_new; j-- > 0;) {
        if (old_chunks[prefix + i].text == new_chunks[prefix + j].text) {
          dp[i * cols + j] = dp[(i + 1) * cols + (j + 1)] + 1;
        } else {
          dp[i * cols + j] =
              std::max(dp[(i + 1) * cols + j], dp[i * cols + (j + 1)]);
        }
      }
    }

    bool in_hunk = false;
    PatchHunk cur;
    auto flush_hunk = [&]() {
      if (in_hunk && (!cur.removed.empty() || !cur.inserted.empty())) {
        patch.hunks.push_back(std::move(cur));
      }
      cur = {};
      in_hunk = false;
    };

    size_t i = 0;
    size_t j = 0;
    while (i < mid_old || j < mid_new) {
      if (i < mid_old && j < mid_new &&
          old_chunks[prefix + i].text == new_chunks[prefix + j].text) {
        flush_hunk();
        ++i;
        ++j;
      } else if (j == mid_new ||
                 (i < mid_old &&
                  dp[(i + 1) * cols + j] >= dp[i * cols + (j + 1)])) {
        if (!in_hunk) {
          in_hunk = true;
          cur.old_offset = old_byte_at(prefix + i);
          cur.new_offset = new_byte_at(prefix + j);
        }
        cur.removed.append(old_chunks[prefix + i].text);
        ++patch.removed_lines;
        ++i;
      } else {
        if (!in_hunk) {
          in_hunk = true;
          cur.old_offset = old_byte_at(prefix + i);
          cur.new_offset = new_byte_at(prefix + j);
        }
        cur.inserted.append(new_chunks[prefix + j].text);
        ++patch.added_lines;
        ++j;
      }
    }
    flush_hunk();
  } else {
    PatchHunk h;
    const size_t old_s = old_byte_at(prefix);
    const size_t old_e = old_byte_at(prefix + mid_old);
    const size_t new_s = new_byte_at(prefix);
    const size_t new_e = new_byte_at(prefix + mid_new);
    h.old_offset = old_s;
    h.new_offset = new_s;
    h.removed.assign(before.substr(old_s, old_e - old_s));
    h.inserted.assign(after.substr(new_s, new_e - new_s));
    patch.removed_lines = mid_old;
    patch.added_lines = mid_new;
    patch.hunks.push_back(std::move(h));
  }
  return patch;
}

std::expected<std::string, std::string> ApplyPatchForward(
    std::string_view before,
    const TextPatch& patch) {
  if (patch.Empty()) {
    return std::string(before);
  }
  std::string out;
  size_t est = before.size();
  for (const auto& h : patch.hunks) {
    if (h.inserted.size() > h.removed.size()) {
      est += h.inserted.size() - h.removed.size();
    }
  }
  out.reserve(est);

  size_t old_cursor = 0;
  for (const auto& h : patch.hunks) {
    if (h.old_offset < old_cursor || h.old_offset > before.size() ||
        h.removed.size() > before.size() - h.old_offset) {
      return std::unexpected("forward patch offset out of bounds");
    }
    out.append(before.substr(old_cursor, h.old_offset - old_cursor));
    if (out.size() != h.new_offset) {
      return std::unexpected("forward patch new_offset mismatch");
    }
    if (before.substr(h.old_offset, h.removed.size()) != h.removed) {
      return std::unexpected("forward patch removed slice mismatch");
    }
    out.append(h.inserted);
    old_cursor = h.old_offset + h.removed.size();
  }
  out.append(before.substr(old_cursor));
  return out;
}

std::expected<std::string, std::string> ApplyPatchBackward(
    std::string_view after,
    const TextPatch& patch) {
  if (patch.Empty()) {
    return std::string(after);
  }
  std::string out;
  size_t est = after.size();
  for (const auto& h : patch.hunks) {
    if (h.removed.size() > h.inserted.size()) {
      est += h.removed.size() - h.inserted.size();
    }
  }
  out.reserve(est);

  size_t new_cursor = 0;
  for (const auto& h : patch.hunks) {
    if (h.new_offset < new_cursor || h.new_offset > after.size() ||
        h.inserted.size() > after.size() - h.new_offset) {
      return std::unexpected("backward patch offset out of bounds");
    }
    out.append(after.substr(new_cursor, h.new_offset - new_cursor));
    if (out.size() != h.old_offset) {
      return std::unexpected("backward patch old_offset mismatch");
    }
    if (after.substr(h.new_offset, h.inserted.size()) != h.inserted) {
      return std::unexpected("backward patch inserted slice mismatch");
    }
    out.append(h.removed);
    new_cursor = h.new_offset + h.inserted.size();
  }
  out.append(after.substr(new_cursor));
  return out;
}

}  // namespace orgness::util
