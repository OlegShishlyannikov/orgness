#include "ui/modals/confirm_modals.hpp"

#include "ui/ftxui_factories.hpp"

#include <utility>

namespace orgness::ui {

std::unique_ptr<IModal> MakeCwdConfirmModal(CwdConfirmSpec spec) {
  auto decide = std::make_shared<std::function<void(bool)>>(
      std::move(spec.on_decide));
  ConfirmModalSpec cfg{
      .id = "cwd_confirm",
      .title = std::string(Tr(spec.lang, TextKey::CwdMissingTitle)),
      .body_lines =
          {
              spec.target_path.string(),
              std::string(Tr(spec.lang, TextKey::CwdCreatePrompt)),
          },
      .confirm_label = std::string(Tr(spec.lang, TextKey::BtnCreate)),
      .cancel_label = std::string(Tr(spec.lang, TextKey::BtnCancel)),
      .hint = {},
      .accent = ftxui::Color::CyanLight,
      .confirm_bg = ftxui::Color::CyanLight,
      .flags = ModalFlags::PausesMedia | ModalFlags::BlocksCaretBlink,
      .default_choice = 0,
      .on_confirm =
          [decide]() {
            if (*decide) (*decide)(true);
          },
      .on_cancel =
          [decide]() {
            if (*decide) (*decide)(false);
          },
  };
  return MakeConfirmModal(std::move(cfg));
}

std::unique_ptr<IModal> MakeRevertModal(RevertConfirmSpec spec) {
  auto decide = std::make_shared<std::function<void(bool)>>(
      std::move(spec.on_decide));
  ConfirmModalSpec cfg{
      .id = "revert_confirm",
      .title = std::string(Tr(spec.lang, TextKey::RevertConflictTitle)),
      .body_lines =
          {
              std::move(spec.conflict_rel_path),
              std::string(Tr(spec.lang, TextKey::RevertConflictPrompt)),
          },
      .confirm_label = std::string(Tr(spec.lang, TextKey::BtnOverwrite)),
      .cancel_label = std::string(Tr(spec.lang, TextKey::BtnCancel)),
      .hint = {},
      .accent = ftxui::Color::RGB(251, 191, 36),
      .confirm_bg = ftxui::Color::RGB(251, 191, 36),
      .flags = ModalFlags::PausesMedia | ModalFlags::BlocksCaretBlink,
      .default_choice = 1,  // Safe default: Cancel
      .on_confirm =
          [decide]() {
            if (*decide) (*decide)(true);
          },
      .on_cancel =
          [decide]() {
            if (*decide) (*decide)(false);
          },
  };
  return MakeConfirmModal(std::move(cfg));
}

}  // namespace orgness::ui
