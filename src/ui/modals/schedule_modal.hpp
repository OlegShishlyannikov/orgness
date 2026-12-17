#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "org/schedule.hpp"
#include "ui/i18n.hpp"
#include "ui/modal.hpp"

namespace orgness::ui {

struct ScheduleModalSpec {
  Lang lang = Lang::En;
  std::string target_node_id;
  std::optional<org::OrgTimestamp> existing_scheduled;
  std::optional<org::OrgTimestamp> existing_deadline;
  // kind: 0 = SCHEDULED, 1 = DEADLINE. ts == nullopt => clear.
  std::function<void(const std::string& target_node_id,
                     int kind,
                     const std::optional<org::OrgTimestamp>& ts)>
      on_commit;
};

[[nodiscard]] std::unique_ptr<IModal> MakeScheduleModal(ScheduleModalSpec spec);

}  // namespace orgness::ui
