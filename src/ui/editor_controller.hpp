#pragma once

#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "ftxui-kitty/component/component.hpp"
#include "ftxui-kitty/dom/elements.hpp"
#include "util/babel.hpp"

namespace orgness::ui {

struct EditorTempCommit {
  bool is_preamble = false;
  std::string node_id;
  size_t consumed_children = 0;
  std::string updated_text;
};

struct BabelCompleted {
  std::string node_id;
  size_t block_index = 0;
  std::string code;
  util::BabelOutcome outcome;
};

// PIMPL controller owning EmbeddedTerminal ($EDITOR overlay + temp file readback)
// and async Babel execution via C++23 std::jthread.
class EditorController {
 public:
  explicit EditorController(std::function<void()> on_wakeup);
  ~EditorController();

  EditorController(const EditorController&) = delete;
  EditorController& operator=(const EditorController&) = delete;
  EditorController(EditorController&&) noexcept;
  EditorController& operator=(EditorController&&) noexcept;

  // Component container to mount into the root FTXUI container hierarchy.
  [[nodiscard]] ftxui::Component EditorSlot() const;

  // Opens an existing file in EmbeddedTerminal at optional (line, column).
  void OpenFile(const std::filesystem::path& path, int line = 0, int column = 0);

  // Writes `initial_text` to a secure 0600 temp file and opens it in $EDITOR.
  [[nodiscard]] std::expected<void, std::string> OpenTempNodeEditor(
      bool is_preamble,
      std::string node_id,
      size_t consumed_children,
      std::string initial_text);

  [[nodiscard]] bool IsEditorOpen() const noexcept;
  [[nodiscard]] bool IsEditorExitPending() const noexcept;
  [[nodiscard]] ftxui::Component ActiveTerminal() const;

  // Reaps a finished EmbeddedTerminal and returns any modified temp-file commit.
  [[nodiscard]] std::optional<EditorTempCommit> ReapEditorIfDone();

  // Renders the embedded editor overlay when active.
  [[nodiscard]] ftxui::Element RenderEditor(ftxui::Element background,
                                            int term_cols,
                                            int term_rows) const;

  // Starts an async Babel block run on a background std::jthread.
  void StartBabel(util::BabelRequest req,
                  std::string node_id,
                  size_t block_index,
                  std::string code);

  // Requests cancellation of a running Babel execution.
  void CancelBabel();

  [[nodiscard]] bool IsBabelRunning() const noexcept;
  [[nodiscard]] std::string BabelLanguage() const;

  // Reaps a completed Babel run (when `allow_deliver` is true, returns the
  // completed result; when false, e.g. during inline edit, keeps it queued).
  [[nodiscard]] std::optional<BabelCompleted> ReapBabelIfDone(
      bool allow_deliver);

  // Cancels & joins background threads and removes any temp files.
  void Shutdown();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace orgness::ui
