#pragma once

#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/dom/elements.hpp"
#include "org/doc_history.hpp"
#include "ui/i18n.hpp"

#include <functional>
#include <memory>
#include <string>

namespace orgness::ui {

enum class UndoDiffMode : uint8_t {
  VsParent,
  VsEntry,
  VsSaved,
};

struct UndoTreePaneHost {
  std::function<org::DocHistory&()> history = {};
  std::function<Lang()> lang = {};
  std::function<std::string(TextKey)> tr = {};
  std::function<void(org::UndoNodeId)> on_preview_node = {};
  std::function<void(org::DocSnapshot)> on_restore_entry = {};
  std::function<void(std::string)> set_note = {};
  std::function<void(bool restore_edit_mode)> on_closed = {};
};

// Emacs-style right split-pane undo-tree visualizer: top-down git-log branch
// graph, live document preview, toggleable unified diff, registers, and
// branch pruning.
class UndoTreePane {
 public:
  explicit UndoTreePane(UndoTreePaneHost host);
  ~UndoTreePane();

  UndoTreePane(const UndoTreePane&) = delete;
  UndoTreePane& operator=(const UndoTreePane&) = delete;
  UndoTreePane(UndoTreePane&&) noexcept;
  UndoTreePane& operator=(UndoTreePane&&) noexcept;

  [[nodiscard]] bool IsOpen() const noexcept;
  [[nodiscard]] int PreferredWidth(int term_cols) const noexcept;
  void Open(org::DocSnapshot entry_snapshot,
            bool restore_edit_mode = false,
            int pane_rows = 24);
  void CommitAndClose();
  void AbortAndClose();

  [[nodiscard]] ftxui::Element Render(int pane_width, int pane_rows);
  bool OnEvent(ftxui::Event event, int pane_width, int pane_rows);
  [[nodiscard]] bool ContainsPoint(int x, int y) const noexcept;

  // Test/inspection helpers.
  [[nodiscard]] bool DiffOpen() const noexcept;
  [[nodiscard]] UndoDiffMode DiffMode() const noexcept;
  [[nodiscard]] bool ShowTimestamps() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace orgness::ui
