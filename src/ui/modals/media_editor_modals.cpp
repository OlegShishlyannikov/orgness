#include "ui/modals/media_editor_modals.hpp"

#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/component/mouse.hpp"
#include "ftxui-kitty/screen/box.hpp"
#include "ui/ftxui_factories.hpp"

namespace orgness::ui {

namespace {

class FullscreenMediaModal final : public IModal {
 public:
  explicit FullscreenMediaModal(MediaController& media) : media_(media) {}

  std::string_view Id() const noexcept override { return "media"; }

  ModalFlags Flags() const noexcept override {
    return ModalFlags::PausesMedia | ModalFlags::BlocksCaretBlink;
  }

  bool IsOpen() const noexcept override { return media_.IsFullscreenOpen(); }

  void Close() override {
    box_ = kEmptyBox;
    media_.CloseFullscreen();
  }

  ftxui::Element Render(ftxui::Element background,
                        int term_cols,
                        int term_rows) override {
    return media_.RenderFullscreen(std::move(background), term_cols, term_rows,
                                   box_);
  }

  bool OnEvent(ftxui::Event event) override {
    using namespace ftxui;
    if (event == Event::Custom) {
      return false;
    }
    if (event.is_mouse()) {
      const auto& m = event.mouse();
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed &&
          HasRenderedBox(box_)) {
        if (!box_.Contain(m.x, m.y)) {
          Close();
        } else if (media_.IsFullscreenAnimated()) {
          media_.ToggleFullscreenPlay();
        }
      }
      return true;
    }
    if (event == Event::Escape || event == Event::Return ||
        event == Event::Character('q')) {
      Close();
      return true;
    }
    if (event == Event::Character(' ')) {
      media_.ToggleFullscreenPlay();
      return true;
    }
    if (event == Event::Character('m')) {
      media_.ToggleFullscreenMute();
      return true;
    }
    if (event == Event::Character('[')) {
      media_.SeekFullscreen(-5.0);
      return true;
    }
    if (event == Event::Character(']')) {
      media_.SeekFullscreen(5.0);
      return true;
    }
    return true;
  }

 private:
  MediaController& media_;
  ftxui::Box box_ = kEmptyBox;
};

class EmbeddedEditorModal final : public IModal {
 public:
  explicit EmbeddedEditorModal(EditorController& editor) : editor_(editor) {}

  std::string_view Id() const noexcept override { return "editor"; }

  ModalFlags Flags() const noexcept override {
    return ModalFlags::PausesMedia | ModalFlags::BlocksBackgroundDrains |
           ModalFlags::BlocksCaretBlink;
  }

  bool IsOpen() const noexcept override { return editor_.IsEditorOpen(); }

  void Close() override {
    // EmbeddedTerminal lifecycle ends via on_exit -> ReapEditorIfDone().
  }

  ftxui::Element Render(ftxui::Element background,
                        int term_cols,
                        int term_rows) override {
    return editor_.RenderEditor(std::move(background), term_cols, term_rows);
  }

  bool OnEvent(ftxui::Event event) override {
    if (event == ftxui::Event::Custom) {
      return false;
    }
    if (auto term = editor_.ActiveTerminal()) {
      term->OnEvent(std::move(event));
    }
    return true;
  }

 private:
  EditorController& editor_;
};

}  // namespace

std::unique_ptr<IModal> MakeFullscreenMediaModal(MediaController& media) {
  return std::make_unique<FullscreenMediaModal>(media);
}

std::unique_ptr<IModal> MakeEmbeddedEditorModal(EditorController& editor) {
  return std::make_unique<EmbeddedEditorModal>(editor);
}

}  // namespace orgness::ui
