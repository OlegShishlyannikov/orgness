#include "ui/modal.hpp"

#include <algorithm>
#include <ranges>
#include <utility>

namespace orgness::ui {

ModalStack::ModalStack(MediaPauseCallback on_media_pause_changed)
    : on_media_pause_changed_(std::move(on_media_pause_changed)) {}

void ModalStack::Push(std::unique_ptr<IModal> modal) {
  if (!modal || !modal->IsOpen()) {
    return;
  }
  const std::string_view id = modal->Id();
  if (!id.empty()) {
    std::erase_if(stack_, [&](const std::unique_ptr<IModal>& existing) {
      if (existing && existing->Id() == id) {
        existing->Close();
        return true;
      }
      return false;
    });
  }
  stack_.push_back(std::move(modal));
  SyncMediaPause();
}

void ModalStack::Pop() {
  if (stack_.empty()) {
    return;
  }
  if (stack_.back()) {
    stack_.back()->Close();
  }
  stack_.pop_back();
  PruneClosed();
}

bool ModalStack::CloseById(std::string_view id) {
  bool removed = false;
  std::erase_if(stack_, [&](const std::unique_ptr<IModal>& m) {
    if (m && m->Id() == id) {
      m->Close();
      removed = true;
      return true;
    }
    return false;
  });
  if (removed) {
    SyncMediaPause();
  }
  return removed;
}

void ModalStack::Clear() {
  for (auto& m : stack_ | std::views::reverse) {
    if (m) {
      m->Close();
    }
  }
  stack_.clear();
  SyncMediaPause();
}

void ModalStack::PruneClosed() {
  std::erase_if(stack_, [](const std::unique_ptr<IModal>& m) {
    return !m || !m->IsOpen();
  });
  SyncMediaPause();
}

bool ModalStack::HasId(std::string_view id) const noexcept {
  return FindById(id) != nullptr;
}

IModal* ModalStack::FindById(std::string_view id) noexcept {
  for (auto& m : stack_) {
    if (m && m->IsOpen() && m->Id() == id) {
      return m.get();
    }
  }
  return nullptr;
}

const IModal* ModalStack::FindById(std::string_view id) const noexcept {
  for (const auto& m : stack_) {
    if (m && m->IsOpen() && m->Id() == id) {
      return m.get();
    }
  }
  return nullptr;
}

IModal* ModalStack::Top() noexcept {
  for (auto& m : stack_ | std::views::reverse) {
    if (m && m->IsOpen()) {
      return m.get();
    }
  }
  return nullptr;
}

const IModal* ModalStack::Top() const noexcept {
  for (const auto& m : stack_ | std::views::reverse) {
    if (m && m->IsOpen()) {
      return m.get();
    }
  }
  return nullptr;
}

bool ModalStack::ShouldPauseMedia() const noexcept {
  return std::ranges::any_of(stack_, [](const std::unique_ptr<IModal>& m) {
    return m && m->IsOpen() && HasFlag(m->Flags(), ModalFlags::PausesMedia);
  });
}

bool ModalStack::BlocksBackgroundDrains() const noexcept {
  return std::ranges::any_of(stack_, [](const std::unique_ptr<IModal>& m) {
    return m && m->IsOpen() &&
           HasFlag(m->Flags(), ModalFlags::BlocksBackgroundDrains);
  });
}

bool ModalStack::BlocksCaretBlink() const noexcept {
  return std::ranges::any_of(stack_, [](const std::unique_ptr<IModal>& m) {
    return m && m->IsOpen() &&
           HasFlag(m->Flags(), ModalFlags::BlocksCaretBlink);
  });
}

ftxui::Element ModalStack::Render(ftxui::Element background,
                                  int term_cols,
                                  int term_rows) {
  ftxui::Element out = std::move(background);
  for (auto& m : stack_) {
    if (m && m->IsOpen()) {
      out = m->Render(std::move(out), term_cols, term_rows);
    }
  }
  return out;
}

bool ModalStack::OnEvent(ftxui::Event event) {
  PruneClosed();
  IModal* top = Top();
  if (!top) {
    return false;
  }
  const bool handled = top->OnEvent(std::move(event));
  PruneClosed();
  return handled;
}

void ModalStack::SyncMediaPause() {
  const bool want_paused = ShouldPauseMedia();
  if (want_paused != media_paused_) {
    media_paused_ = want_paused;
    if (on_media_pause_changed_) {
      on_media_pause_changed_(media_paused_);
    }
  }
}

}  // namespace orgness::ui
