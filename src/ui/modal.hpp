#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/dom/elements.hpp"

namespace orgness::ui {

enum class ModalFlags : uint8_t {
  None = 0,
  PausesMedia = 1 << 0,
  BlocksBackgroundDrains = 1 << 1,
  BlocksCaretBlink = 1 << 2,
};

[[nodiscard]] constexpr ModalFlags operator|(ModalFlags a,
                                             ModalFlags b) noexcept {
  return static_cast<ModalFlags>(static_cast<uint8_t>(a) |
                                 static_cast<uint8_t>(b));
}

[[nodiscard]] constexpr bool HasFlag(ModalFlags flags,
                                     ModalFlags bit) noexcept {
  return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(bit)) != 0;
}

// Polymorphic modal overlay managed by ModalStack.
class IModal {
 public:
  virtual ~IModal() = default;

  [[nodiscard]] virtual std::string_view Id() const noexcept = 0;
  [[nodiscard]] virtual ModalFlags Flags() const noexcept = 0;
  [[nodiscard]] virtual bool IsOpen() const noexcept = 0;
  virtual void Close() = 0;

  // Overlays this modal onto `background` for a terminal of (term_cols x term_rows).
  [[nodiscard]] virtual ftxui::Element Render(ftxui::Element background,
                                              int term_cols,
                                              int term_rows) = 0;

  // Handles an input event when this modal is top-most on the stack.
  [[nodiscard]] virtual bool OnEvent(ftxui::Event event) = 0;
};

// LIFO modal stack providing a single source of truth for Z-order across both
// Render() (bottom-to-top) and OnEvent() (top-first), plus automatic media
// pause/resume transitions whenever any PausesMedia modal opens or closes.
class ModalStack {
 public:
  using MediaPauseCallback = std::function<void(bool paused)>;

  explicit ModalStack(MediaPauseCallback on_media_pause_changed = {});

  // Pushes a modal onto the stack (replacing any existing modal with the same Id).
  void Push(std::unique_ptr<IModal> modal);

  // Closes and pops the top modal (if any).
  void Pop();

  // Closes and removes a modal by Id (if present). Returns true if removed.
  bool CloseById(std::string_view id);

  // Closes all open modals.
  void Clear();

  // Removes any modals whose IsOpen() became false and reconciles media pause.
  void PruneClosed();

  [[nodiscard]] bool Empty() const noexcept { return stack_.empty(); }
  [[nodiscard]] size_t Size() const noexcept { return stack_.size(); }
  [[nodiscard]] bool HasId(std::string_view id) const noexcept;
  [[nodiscard]] IModal* FindById(std::string_view id) noexcept;
  [[nodiscard]] const IModal* FindById(std::string_view id) const noexcept;
  [[nodiscard]] IModal* Top() noexcept;
  [[nodiscard]] const IModal* Top() const noexcept;

  [[nodiscard]] bool ShouldPauseMedia() const noexcept;
  [[nodiscard]] bool BlocksBackgroundDrains() const noexcept;
  [[nodiscard]] bool BlocksCaretBlink() const noexcept;

  // Renders all open modals bottom-to-top over `background`.
  [[nodiscard]] ftxui::Element Render(ftxui::Element background,
                                      int term_cols,
                                      int term_rows);

  // Dispatches `event` to the top-most open modal. Returns true if consumed.
  [[nodiscard]] bool OnEvent(ftxui::Event event);

 private:
  void SyncMediaPause();

  std::vector<std::unique_ptr<IModal>> stack_;
  MediaPauseCallback on_media_pause_changed_;
  bool media_paused_ = false;
};

}  // namespace orgness::ui
