#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <termios.h>
#include <utility>
#include <vector>

#include "ftxui-kitty/component/event.hpp"
#include "org/document.hpp"
#include "org/schedule.hpp"

namespace orgness::ui {

// RAII guard disabling terminal software flow control (IXON/IXOFF) so
// Ctrl+S and Ctrl+Q reach the TUI.
class FlowControlGuard {
 public:
  FlowControlGuard();
  ~FlowControlGuard();

  FlowControlGuard(const FlowControlGuard&) = delete;
  FlowControlGuard& operator=(const FlowControlGuard&) = delete;

 private:
  termios saved_{};
  bool active_ = false;
};

enum class PromptMode {
  None,
  Search,
  Filter,
  Merge,
  Rename,
  Attach,
  Property,
};

[[nodiscard]] std::string_view PromptPrefix(PromptMode mode) noexcept;

// Clipboard & external launcher helpers (backed by util::RunSubprocess).
[[nodiscard]] std::string Base64Encode(std::string_view data);
void CopyToClipboardOsc52(std::string_view text);
void WriteClipboardText(std::string_view text);
[[nodiscard]] std::string ReadClipboardText(const std::string& fallback);
[[nodiscard]] std::string ReadClipboardPng();
[[nodiscard]] std::expected<void, std::string> LaunchExternalUrl(
    std::string_view url);

// Search & display helpers.
struct FoldedSearchIndex {
  std::string folded;
  std::vector<uint32_t> byte_map;
  size_t source_size = 0;
  size_t source_hash = 0;
  bool valid = false;

  void Clear() noexcept {
    folded.clear();
    folded.shrink_to_fit();
    byte_map.clear();
    byte_map.shrink_to_fit();
    source_size = 0;
    source_hash = 0;
    valid = false;
  }

  [[nodiscard]] bool MatchesSource(std::string_view haystack) const noexcept;
};

[[nodiscard]] FoldedSearchIndex BuildFoldedSearchIndex(
    std::string_view haystack);
[[nodiscard]] std::vector<uint32_t> FindMatchesInIndex(
    const FoldedSearchIndex& index,
    std::string_view query);
[[nodiscard]] std::vector<uint32_t> FindMatches(std::string_view haystack,
                                                std::string_view query);
[[nodiscard]] bool HasNonWhitespace(std::string_view sv) noexcept;
[[nodiscard]] std::string SanitizeOrgLinkLabel(std::string_view raw,
                                               std::string_view untitled);
[[nodiscard]] std::string FormatShortScheduleClock(
    const org::OrgTimestamp& ts,
    std::chrono::system_clock::time_point now);
[[nodiscard]] std::string FormatRepeaterSuffix(const org::OrgRepeater& rep);
[[nodiscard]] std::string TruncateDisplayCols(std::string_view text,
                                              int max_cols,
                                              bool* was_truncated = nullptr,
                                              bool append_ellipsis = true);
[[nodiscard]] std::pair<std::string, std::string> SplitDraftTitleAndBody(
    std::string_view edited);
[[nodiscard]] std::string DeriveAssistantTitle(std::string_view body,
                                               org::NodeStatus status);

// Key decoding helpers (unified across legacy ESC, Kitty CSI-u, xterm modifyOtherKeys).
[[nodiscard]] std::string FormatKeyDebug(const ftxui::Event& event);
[[nodiscard]] bool IsDebuggableKeyEvent(const ftxui::Event& event);
[[nodiscard]] bool IsAltReturn(const ftxui::Event& event);
[[nodiscard]] bool IsSendPromptEvent(const ftxui::Event& event);
[[nodiscard]] bool IsAltLetter(const ftxui::Event& event, char lower_letter);
[[nodiscard]] bool IsCtrlLetter(const ftxui::Event& event, char lower_letter);

}  // namespace orgness::ui
