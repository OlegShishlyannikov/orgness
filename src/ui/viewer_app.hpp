#pragma once

#include <filesystem>
#include <memory>
#include <string>

#include "org/document.hpp"

namespace orgness::ui {

struct ViewerOptions {
  std::filesystem::path file_path;
  std::string display_name;
  bool use_kitty = true;
  bool debug_keys = false;
  bool dangerous_mode = false;
};

// PIMPL facade composing DocViewController, LlmBridge, MediaController,
// EditorController, BackgroundTimers, and ModalStack inside FTXUI's event loop.
class ViewerApp {
 public:
  ViewerApp(org::OrgDocument& doc, const ViewerOptions& options);
  ~ViewerApp();

  ViewerApp(const ViewerApp&) = delete;
  ViewerApp& operator=(const ViewerApp&) = delete;
  ViewerApp(ViewerApp&&) noexcept;
  ViewerApp& operator=(ViewerApp&&) noexcept;

  int Run();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

int RunViewer(org::OrgDocument& doc, const ViewerOptions& options);

}  // namespace orgness::ui
