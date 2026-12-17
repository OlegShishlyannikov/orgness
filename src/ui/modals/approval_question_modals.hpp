#pragma once

#include <functional>
#include <memory>
#include <string>

#include "llm/runner.hpp"
#include "ui/i18n.hpp"
#include "ui/modal.hpp"

namespace orgness::ui {

struct ApprovalModalSpec {
  Lang lang = Lang::En;
  llm::ApprovalRequest request;
  std::function<void(uint64_t request_id, llm::ApprovalDecision decision)>
      on_decide;
  std::function<void(const std::string& assistant_node_id)> on_cancel_run;
};

struct QuestionModalSpec {
  Lang lang = Lang::En;
  llm::QuestionRequest request;
  std::function<void(uint64_t request_id, llm::QuestionAnswer answer)> on_submit;
  std::function<void(const std::string& assistant_node_id)> on_cancel_run;
};

// Formats an ApprovalRequest as a native Org-mode document (* TOOL ...,
// :PROPERTIES:, syntax-highlighted #+begin_src block, and foldable Arguments).
[[nodiscard]] std::string BuildApprovalOrgSource(
    const llm::ApprovalRequest& request,
    Lang lang);

[[nodiscard]] std::unique_ptr<IModal> MakeApprovalModal(ApprovalModalSpec spec);
[[nodiscard]] std::unique_ptr<IModal> MakeQuestionModal(QuestionModalSpec spec);

}  // namespace orgness::ui
