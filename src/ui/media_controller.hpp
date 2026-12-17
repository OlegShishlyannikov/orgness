#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "ftxui-kitty/dom/elements.hpp"
#include "ftxui-kitty/screen/box.hpp"
#include "ftxui-org/media.hpp"
#include "ftxui-org/org_view.hpp"

namespace orgness::ui {

// PIMPL controller owning inline Kitty MediaManager + fullscreen media modal state.
class MediaController {
 public:
  MediaController(bool kitty_active,
                  std::filesystem::path base_dir,
                  std::function<void()> on_wakeup);
  ~MediaController();

  MediaController(const MediaController&) = delete;
  MediaController& operator=(const MediaController&) = delete;
  MediaController(MediaController&&) noexcept;
  MediaController& operator=(MediaController&&) noexcept;

  [[nodiscard]] bool IsKittyActive() const noexcept;
  [[nodiscard]] ftxui_org::MediaManager* InlineManager() noexcept;

  // Attaches inline media hooks onto `org_view` if Kitty graphics are enabled.
  void AttachToOrgView(ftxui_org::OrgViewModel& org_view);

  // Re-anchors inline media relative path resolution when switching session files.
  void ResetBaseDir(std::filesystem::path new_base_dir,
                    ftxui_org::OrgViewModel& org_view);

  // Called automatically by ModalStack when any PausesMedia modal opens/closes.
  void SetPausedByModal(bool paused);

  // Pumps pending decoded frames for both inline and fullscreen media.
  // Returns true if inline OrgView layout needs invalidation.
  [[nodiscard]] bool PumpPendingFrames();

  // Fullscreen media session lifecycle (paired with MakeFullscreenMediaModal).
  void OpenFullscreen(const std::filesystem::path& path, std::string mime);
  void CloseFullscreen();
  [[nodiscard]] bool IsFullscreenOpen() const noexcept;
  [[nodiscard]] bool IsFullscreenAnimated() const noexcept;

  void ToggleFullscreenPlay();
  void ToggleFullscreenMute();
  void SeekFullscreen(double delta_seconds);

  [[nodiscard]] ftxui::Element RenderFullscreen(ftxui::Element background,
                                                int term_cols,
                                                int term_rows,
                                                ftxui::Box& modal_box_out);

  void Shutdown();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace orgness::ui
