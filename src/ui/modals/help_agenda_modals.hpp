#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include "llm/global_config.hpp"
#include "org/document.hpp"
#include "ui/i18n.hpp"
#include "ui/modal.hpp"

namespace orgness::ui {

[[nodiscard]] std::string BuildAgendaOrgSource(
    const org::OrgDocument& doc,
    std::chrono::system_clock::time_point now,
    Lang lang,
    const llm::GlobalConfig* global_cfg);

[[nodiscard]] std::unique_ptr<IModal> MakeHelpModal(Lang lang);

[[nodiscard]] std::unique_ptr<IModal> MakeAgendaModal(
    std::string agenda_org_source,
    std::function<void(const std::string& target_node_id)> on_jump_to_node);

}  // namespace orgness::ui
