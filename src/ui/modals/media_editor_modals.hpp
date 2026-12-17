#pragma once

#include <memory>

#include "ui/editor_controller.hpp"
#include "ui/media_controller.hpp"
#include "ui/modal.hpp"

namespace orgness::ui {

[[nodiscard]] std::unique_ptr<IModal> MakeFullscreenMediaModal(
    MediaController& media);

[[nodiscard]] std::unique_ptr<IModal> MakeEmbeddedEditorModal(
    EditorController& editor);

}  // namespace orgness::ui
