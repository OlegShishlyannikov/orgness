#pragma once

#include "ui/viewer_app.hpp"

#include "ftxui-kitty/component/captured_mouse.hpp"
#include "ftxui-kitty/component/component.hpp"
#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/component/screen_interactive.hpp"
#include "ftxui-kitty/dom/elements.hpp"
#include "ftxui-kitty/screen/box.hpp"
#include "ftxui-kitty/screen/terminal.hpp"
#include "ui/background_timers.hpp"
#include "ui/doc_view_controller.hpp"
#include "ui/editor_controller.hpp"
#include "ui/ftxui_factories.hpp"
#include "ui/i18n.hpp"
#include "ui/llm_bridge.hpp"
#include "ui/media_controller.hpp"
#include "ui/modal.hpp"
#include "ui/platform_io.hpp"
#include "ui/undo_tree_pane.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace orgness::ui {

struct ViewerApp::Impl {
  org::OrgDocument& doc;
  ViewerOptions options;
  FlowControlGuard flow_guard;
  bool kitty_active = false;
  std::filesystem::path startup_cwd;

  Lang ui_lang = LoadSavedLang(DefaultLangConfigPath());
  std::string transient_note;
  std::string last_key_debug;

  ftxui::ScreenInteractive screen = ftxui::ScreenInteractive::Fullscreen();
  std::atomic<bool> wakeup_pending{false};

  // Subsystems (initialized in dependency order).
  std::unique_ptr<MediaController> media;
  std::unique_ptr<EditorController> editor;
  std::unique_ptr<BackgroundTimers> timers;
  std::unique_ptr<ModalStack> modals;
  std::unique_ptr<DocViewController> dv;
  std::unique_ptr<LlmBridge> llm;
  std::unique_ptr<UndoTreePane> undo_tree;

  // Interactive LLM modal sync tracking.
  uint64_t active_approval_id = 0;
  uint64_t active_question_id = 0;

  // Prompt bar state.
  PromptMode prompt_mode = PromptMode::None;
  bool prompt_open = false;
  std::string prompt_buf;
  int prompt_cursor = 0;
  std::string prompt_target_id;
  std::vector<std::string> prompt_merge_ids;
  bool filter_was_active = false;
  std::string filter_prev_query;
  ftxui::Component prompt_input;
  ftxui::Component prompt_maybe;

  // Mouse drag & scrollbar state.
  ftxui::Box scrollbar_box = kEmptyBox;
  bool dragging_scrollbar = false;
  ftxui::CapturedMouse scroll_capture;
  bool dragging_edit_selection = false;
  ftxui::CapturedMouse edit_drag_capture;
  bool shut_down = false;

  // Lifecycle, geometry & rendering (viewer_app.cpp).
  Impl(org::OrgDocument& d, const ViewerOptions& opts);
  ~Impl();

  void Shutdown();
  void CancelActiveMouseDrags();
  std::string TrStr(TextKey k) const { return std::string(Tr(ui_lang, k)); }
  void PostWakeup();
  void ResyncScheduler();
  ftxui::Dimensions TermSize() const;
  bool ShowFilterFooter() const;
  bool ShowFooterNote() const;
  int PaneRows() const;
  int ContentWidth() const {
    const int dimx = TermSize().dimx;
    const int split_w = (undo_tree && undo_tree->IsOpen())
                            ? (undo_tree->PreferredWidth(dimx) + 1)
                            : 0;
    return std::max(1, dimx - 3 - split_w);
  }
  void ToggleUndoTree();
  void SyncCaretBlink(bool reset_phase);
  void InitPromptInput();
  void OpenPrompt(PromptMode mode, std::string initial = {});
  void ClosePrompt();
  void PumpBackgroundEvents();
  ftxui::Element RenderFrame();
  FooterState BuildFooterState() const;
  void ScrollFromMouseY(int mouse_y);
  int Run();

  // Modal openers, external editor, checkpoints & Babel (viewer_app_modals.cpp).
  void OpenFileInEditor(const std::filesystem::path& path, int line, int col);
  void OpenNodeExternalEditor(const std::string& node_id, bool as_preamble);
  void OpenMediaModal(const std::filesystem::path& path,
                      const std::string& mime);
  void OpenCwdConfirmModal(const std::filesystem::path& target_path);
  void OpenHelpModal();
  void OpenAgendaModal();
  void OpenScheduleModal(const std::string& node_id);
  void OpenLanguageModal();
  void OpenProfileModal();
  void OpenSessionsModal();
  void SyncWorkerInteractiveModals();
  void TriggerRevertCheckpointsAtCursor();
  void TriggerBabelRunOrCancel();

  // Input event routing (viewer_app_events.cpp).
  void HandlePasteClipboardPng();
  void CommitPromptValue(PromptMode mode,
                         const std::string& value,
                         const std::string& target,
                         const std::vector<std::string>& merge_ids);
  bool HandlePromptEvent(const ftxui::Event& event);
  bool HandleMouseEvent(ftxui::Event event);
  bool HandleEditModeEvent(const ftxui::Event& event);
  bool HandleViewModeCommand(const ftxui::Event& event);
  bool HandleViewModeEvent(const ftxui::Event& event);
  bool HandleEvent(ftxui::Event event);
};

}  // namespace orgness::ui
