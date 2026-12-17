#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "ui/i18n.hpp"
#include "ui/modal.hpp"
#include "ui/session_manager.hpp"

namespace orgness::ui {

struct SessionsModalSpec {
  Lang lang = Lang::En;
  std::filesystem::path current_file;
  std::filesystem::path sessions_dir;
  std::filesystem::path fallback_dir;
  std::filesystem::path effective_cwd;
  std::string default_profile;
  std::vector<RecentSessionEntry> sessions;
  std::vector<SessionTemplate> templates;

  std::function<bool()> can_switch;
  std::function<void(const std::filesystem::path& path,
                     const std::string& jump_id)>
      on_open_session;
  std::function<void(const std::string& error_note)> on_error;
};

[[nodiscard]] std::unique_ptr<IModal> MakeSessionsModal(SessionsModalSpec spec);

}  // namespace orgness::ui
