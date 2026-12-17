#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "ui/i18n.hpp"
#include "ui/modal.hpp"

namespace orgness::ui {

struct CwdConfirmSpec {
  std::filesystem::path target_path;
  Lang lang = Lang::En;
  std::function<void(bool create_dir)> on_decide;
};

struct RevertConfirmSpec {
  std::string conflict_rel_path;
  Lang lang = Lang::En;
  std::function<void(bool force_overwrite)> on_decide;
};

[[nodiscard]] std::unique_ptr<IModal> MakeCwdConfirmModal(CwdConfirmSpec spec);
[[nodiscard]] std::unique_ptr<IModal> MakeRevertModal(RevertConfirmSpec spec);

}  // namespace orgness::ui
