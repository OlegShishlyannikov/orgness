#pragma once

#include <functional>
#include <memory>
#include <string>

#include "llm/global_config.hpp"
#include "ui/i18n.hpp"
#include "ui/modal.hpp"

namespace orgness::ui {

struct ProfileModalSpec {
  Lang lang = Lang::En;
  llm::GlobalConfig global_config;
  std::string session_profile;
  std::string branch_target_id;  // empty if branch scope is unavailable
  std::string branch_profile;
  // scope: 0 = session (#+PROFILE), 1 = branch (:PROFILE: property).
  // profile_name empty => clear.
  std::function<void(int scope,
                     const std::string& target_id,
                     const std::string& profile_name)>
      on_apply;
};

[[nodiscard]] std::unique_ptr<IModal> MakeLanguageModal(
    Lang current_lang,
    std::function<void(Lang next_lang)> on_apply);

[[nodiscard]] std::unique_ptr<IModal> MakeProfileModal(ProfileModalSpec spec);

}  // namespace orgness::ui
