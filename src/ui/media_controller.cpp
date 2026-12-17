#include "ui/media_controller.hpp"

#include <algorithm>
#include <utility>

namespace orgness::ui {

struct MediaController::Impl {
  bool kitty_active = false;
  std::filesystem::path base_dir;
  std::function<void()> on_wakeup;

  std::unique_ptr<ftxui_org::MediaManager> inline_mgr;

  std::unique_ptr<ftxui_org::MediaManager> modal_mgr;
  ftxui_org::LinkSpan modal_link{};
  std::string modal_mime;
  bool modal_animated = false;
  bool paused_by_modal = false;

  Impl(bool kitty,
       std::filesystem::path dir,
       std::function<void()> wakeup)
      : kitty_active(kitty),
        base_dir(std::move(dir)),
        on_wakeup(std::move(wakeup)) {
    if (kitty_active) {
      inline_mgr =
          std::make_unique<ftxui_org::MediaManager>(base_dir, on_wakeup);
    }
  }

  ~Impl() { Shutdown(); }

  void Shutdown() {
    CloseFullscreen();
    if (inline_mgr) {
      inline_mgr->Shutdown();
      inline_mgr.reset();
    }
  }

  void CloseFullscreen() {
    if (!modal_mgr) {
      return;
    }
    modal_mgr->Shutdown();
    modal_mgr.reset();
    modal_mime.clear();
    modal_animated = false;
  }
};

MediaController::MediaController(bool kitty_active,
                                 std::filesystem::path base_dir,
                                 std::function<void()> on_wakeup)
    : impl_(std::make_unique<Impl>(kitty_active,
                                   std::move(base_dir),
                                   std::move(on_wakeup))) {}

MediaController::~MediaController() = default;
MediaController::MediaController(MediaController&&) noexcept = default;
MediaController& MediaController::operator=(MediaController&&) noexcept =
    default;

bool MediaController::IsKittyActive() const noexcept {
  return impl_ && impl_->kitty_active;
}

ftxui_org::MediaManager* MediaController::InlineManager() noexcept {
  return impl_ ? impl_->inline_mgr.get() : nullptr;
}

void MediaController::AttachToOrgView(ftxui_org::OrgViewModel& org_view) {
  if (impl_ && impl_->inline_mgr) {
    org_view.SetMediaHooks(impl_->inline_mgr->MakeHooks());
  }
}

void MediaController::ResetBaseDir(std::filesystem::path new_base_dir,
                                   ftxui_org::OrgViewModel& org_view) {
  if (!impl_) {
    return;
  }
  impl_->base_dir = std::move(new_base_dir);
  if (!impl_->kitty_active) {
    return;
  }
  if (impl_->inline_mgr) {
    impl_->inline_mgr->Shutdown();
    impl_->inline_mgr.reset();
  }
  impl_->inline_mgr = std::make_unique<ftxui_org::MediaManager>(
      impl_->base_dir, impl_->on_wakeup);
  impl_->inline_mgr->SetEnabled(org_view.InlineMediaEnabled());
  if (impl_->paused_by_modal) {
    impl_->inline_mgr->SetPausedAll(true);
  }
  org_view.SetMediaHooks(impl_->inline_mgr->MakeHooks());
}

void MediaController::SetPausedByModal(bool paused) {
  if (!impl_) {
    return;
  }
  impl_->paused_by_modal = paused;
  if (impl_->inline_mgr) {
    impl_->inline_mgr->SetPausedAll(paused);
  }
}

bool MediaController::PumpPendingFrames() {
  if (!impl_) {
    return false;
  }
  bool inline_dirty = false;
  if (impl_->inline_mgr && impl_->inline_mgr->PumpPendingFrames()) {
    inline_dirty = true;
  }
  if (impl_->modal_mgr) {
    impl_->modal_mgr->PumpPendingFrames();
  }
  return inline_dirty;
}

void MediaController::OpenFullscreen(const std::filesystem::path& path,
                                     std::string mime) {
  if (!impl_) {
    return;
  }
  impl_->CloseFullscreen();
  std::error_code ec;
  const std::filesystem::path abs = std::filesystem::absolute(path, ec);
  impl_->modal_link = {};
  impl_->modal_link.kind = ftxui_org::LinkKind::File;
  impl_->modal_link.target = "file:" + (ec ? path.string() : abs.string());
  impl_->modal_mime = std::move(mime);
  impl_->modal_animated = false;
  impl_->modal_mgr = std::make_unique<ftxui_org::MediaManager>(
      std::filesystem::path{}, impl_->on_wakeup);
  impl_->modal_mgr->SetAllowUpscale(true);
  impl_->modal_mgr->OnVisibleChanged({impl_->modal_link.target});
}

void MediaController::CloseFullscreen() {
  if (impl_) {
    impl_->CloseFullscreen();
  }
}

bool MediaController::IsFullscreenOpen() const noexcept {
  return impl_ && impl_->modal_mgr != nullptr;
}

bool MediaController::IsFullscreenAnimated() const noexcept {
  return impl_ && impl_->modal_animated;
}

void MediaController::ToggleFullscreenPlay() {
  if (impl_ && impl_->modal_mgr) {
    impl_->modal_mgr->TogglePlay(impl_->modal_link);
  }
}

void MediaController::ToggleFullscreenMute() {
  if (impl_ && impl_->modal_mgr) {
    impl_->modal_mgr->ToggleMute(impl_->modal_link);
  }
}

void MediaController::SeekFullscreen(double delta_seconds) {
  if (impl_ && impl_->modal_mgr) {
    impl_->modal_mgr->Seek(impl_->modal_link, delta_seconds);
  }
}

ftxui::Element MediaController::RenderFullscreen(ftxui::Element background,
                                                 int term_cols,
                                                 int term_rows,
                                                 ftxui::Box& modal_box_out) {
  using namespace ftxui;
  if (!impl_ || !impl_->modal_mgr) {
    return background;
  }
  const int max_w = std::max(4, term_cols - 8);
  const int max_h = std::max(4, term_rows - 6);
  const auto res = impl_->modal_mgr->Resolve(impl_->modal_link, max_w, max_h);
  impl_->modal_animated = res.is_animated;
  Element content;
  if (res.image && res.cols > 0 && res.rows > 0) {
    Elements inner;
    inner.push_back(kittyImage(res.image) | size(WIDTH, EQUAL, res.cols) |
                    size(HEIGHT, EQUAL, res.rows));
    if (res.is_animated && !res.status_suffix.empty()) {
      inner.push_back(text(res.status_suffix) | dim | center);
    }
    content = vbox(std::move(inner));
  } else if (res.missing) {
    const std::string label =
        "cannot decode: " +
        (impl_->modal_mime.empty() ? "unknown" : impl_->modal_mime);
    content = text(label) | dim;
  }
  if (!content) {
    return background;
  }
  Element modal = vbox({
                      text(""),
                      hbox({text(" "), std::move(content), text(" ")}),
                      text(""),
                  }) |
                  bgcolor(Color::RGB(16, 18, 24)) | reflect(modal_box_out) |
                  clear_under | center;
  return dbox({std::move(background), std::move(modal)});
}

void MediaController::Shutdown() {
  if (impl_) {
    impl_->Shutdown();
  }
}

}  // namespace orgness::ui
