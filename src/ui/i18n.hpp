#pragma once

#include <array>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace orgness::ui {

enum class Lang {
  En,
  Ru,
};

enum class TextKey {
  // Common buttons
  BtnCancel,
  BtnCreate,
  BtnApply,
  BtnClear,
  BtnAllow,
  BtnAlwaysPrefix,
  BtnDeny,

  // CWD modal
  CwdMissingTitle,
  CwdCreatePrompt,

  // Approval modal
  ApprovalTitlePrefix,
  ApprovalHint,
  ApprovalArgsHeading,

  // Question modal
  QuestionTitle,
  QuestionOtherLabel,
  BtnSubmit,
  QuestionHintSingle,
  QuestionHintMulti,

  // Session manager modal
  SessionsTitle,
  SessionsTabRecent,
  SessionsTabTemplates,
  SessionsTabSearch,
  SessionsFilterLabel,
  SessionsNewTitleLabel,
  SessionsSearchLabel,
  SessionsEmpty,
  SessionsHint,
  NoteSessionSwitchedPrefix,

  // Schedule modal
  SchedTabScheduled,
  SchedTabDeadline,
  SchedWeekdays,
  SchedTime,
  SchedRepeat,
  SchedRepeatNone,

  // Agenda modal
  AgendaUntitled,
  AgendaScheduledHeading,
  AgendaScheduledEmpty,
  AgendaDeadlinesHeading,
  AgendaDeadlinesEmpty,
  AgendaNoteSuffix,

  // Language modal
  LangTitle,
  LangEnglish,
  LangRussian,
  NoteLangChanged,

  // Profile modal
  ProfileTitle,
  ProfileScopeSession,
  ProfileScopeBranch,
  ProfileEmptyHint,
  ProfileClearOption,
  NoteProfileSetPrefix,
  NoteProfileCleared,

  // Footer
  FooterEdit,
  FooterEditReadOnly,
  FooterDiskChanged,
  FooterRunningWord,
  FooterCancelWord,
  FooterNarrow,
  FooterNarrowHint,
  FooterFilter,
  FooterPlanMode,
  FooterDangerousMode,
  FooterSchedPrefix,
  FooterSchedDue,
  FooterDeadlineUrgent,

  // Status notices
  NoteReadOnly,
  NoteUndo,
  NoteRedo,
  NoteNothingToUndo,
  NoteNothingToRedo,
  NoteSaved,
  NoteCancelled,
  NoteCancelling,
  NoteCopied,
  NoteOpened,
  NoteNoFilePath,
  NoteCwdNotCreated,
  NoteCwdNotDir,
  NoteScheduleCleared,
  NoteScheduleAutoRunHint,
  NoteNoScheduleToClear,
  NoteScheduledPrefix,
  NoteDeadlineCleared,
  NoteNoDeadlineToClear,
  NoteDeadlinePrefix,
  NoteCompacting,
  NoteCompacted,
  NoteNothingToCompact,
  SummaryDefaultTitle,
  NotePlanModeOn,
  NotePlanModeOff,
  NoteDangerousModeOn,
  NoteDangerousModeOff,
  NoteNoCheckpoint,
  NoteRevertedPrefix,
  RevertConflictTitle,
  RevertConflictPrompt,
  BtnOverwrite,
  NoteCancelRunningLlm,
  NoteCannotDeleteSystem,
  NoteSubtreeContainsSystem,
  NoteDeletedSingle,
  NoteDeletedPrefix,
  NoteDeletedSuffix,
  NoteMediaOn,
  NoteMediaOff,
  NoteExitThreadView,
  NoteSelectUserOrMerge,
  NoteEmptyPrompt,
  NoteMarkTwoNodes,
  NoteNoSrcBlock,
  NoteAnchorNotFound,
  NoteKittyRequired,
  NoteLlmError,
  NoteInvalidPropertyKey,
  NotePropertyHint,
  NoteMultipleRunsCancelHint,

  // Undo-tree visualizer
  UndoTreeTitle,
  UndoTreeNodesWord,
  UndoTreeBranchesWord,
  UndoTreeDiffVsParent,
  UndoTreeDiffVsEntry,
  UndoTreeDiffVsSaved,
  UndoTreeDiffEmpty,
  UndoTreeHint,
  UndoTreeRegisterStorePrompt,
  UndoTreeRegisterJumpPrompt,
  UndoTreeRegisterStoredPrefix,
  UndoTreeRegisterNotSet,
  UndoTreeJumpedSaved,
  UndoTreeNoSaved,
  UndoTreePruned,
  UndoTreePruneProtected,
  UndoTreeBranchHintSuffix,
};

std::string_view LangCode(Lang lang);
std::optional<Lang> ParseLangCode(std::string_view text);
std::filesystem::path DefaultLangConfigPath();
Lang LoadSavedLang(const std::filesystem::path& path = DefaultLangConfigPath());
bool SaveLang(Lang lang,
              const std::filesystem::path& path = DefaultLangConfigPath(),
              std::string* error_out = nullptr);

std::string_view Tr(Lang lang, TextKey key);
const std::array<std::string_view, 12>& MonthNames(Lang lang);
std::string FormatRelativeDurationLocalized(Lang lang,
                                            std::chrono::seconds delta);
std::string BuildHelpOrgSource(Lang lang);

}  // namespace orgness::ui
