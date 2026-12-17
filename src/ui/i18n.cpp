#include "ui/i18n.hpp"

#include "org/document.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <system_error>

namespace orgness::ui {

std::string_view LangCode(Lang lang) {
  switch (lang) {
    case Lang::En:
      return "en";
    case Lang::Ru:
      return "ru";
  }
  return "en";
}

std::optional<Lang> ParseLangCode(std::string_view text) {
  const std::string low = util::ToLowerAscii(util::TrimAllWs(text));
  if (low == "en" || low.starts_with("en_") || low.starts_with("en-") ||
      low == "english") {
    return Lang::En;
  }
  if (low == "ru" || low.starts_with("ru_") || low.starts_with("ru-") ||
      low == "russian") {
    return Lang::Ru;
  }
  return std::nullopt;
}

std::filesystem::path DefaultLangConfigPath() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME");
      xdg != nullptr && xdg[0] != '\0') {
    return std::filesystem::path(xdg) / "orgness" / "lang";
  }
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return std::filesystem::path(home) / ".config" / "orgness" / "lang";
  }
  return {};
}

Lang LoadSavedLang(const std::filesystem::path& path) {
  if (path.empty()) {
    return Lang::En;
  }
  std::ifstream in(path);
  if (!in) {
    return Lang::En;
  }
  std::string line;
  std::getline(in, line);
  return ParseLangCode(line).value_or(Lang::En);
}

bool SaveLang(Lang lang,
              const std::filesystem::path& path,
              std::string* error_out) {
  if (path.empty()) {
    if (error_out) {
      *error_out = "config path is unavailable";
    }
    return false;
  }
  std::error_code ec;
  if (const auto parent = path.parent_path(); !parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      if (error_out) {
        *error_out = ec.message();
      }
      return false;
    }
  }
  const std::string payload = std::string(LangCode(lang)) + "\n";
  const auto res = org::WriteFileAtomicSimple(path, payload);
  if (res.status != org::SaveStatus::Ok) {
    if (error_out) {
      *error_out = res.error;
    }
    return false;
  }
  return true;
}

std::string_view Tr(Lang lang, TextKey key) {
  const bool ru = (lang == Lang::Ru);
  switch (key) {
    case TextKey::BtnCancel:
      return ru ? "Отмена" : "Cancel";
    case TextKey::BtnCreate:
      return ru ? "Создать" : "Create";
    case TextKey::BtnApply:
      return ru ? "Задать" : "Set";
    case TextKey::BtnClear:
      return ru ? "Сбросить" : "Clear";
    case TextKey::BtnAllow:
      return ru ? "Разрешить" : "Allow";
    case TextKey::BtnAlwaysPrefix:
      return ru ? "Всегда" : "Always";
    case TextKey::BtnDeny:
      return ru ? "Отклонить" : "Deny";

    case TextKey::CwdMissingTitle:
      return ru ? "Директория CWD не существует" : "CWD directory does not exist";
    case TextKey::CwdCreatePrompt:
      return ru ? "Создать путь?" : "Create path?";

    case TextKey::ApprovalTitlePrefix:
      return ru ? "Подтверждение: " : "Approve: ";
    case TextKey::ApprovalHint:
      return ru
                 ? "←/→ выбор · Enter применить · д/в/н быстро · ↑/↓ прокрутка · Tab свернуть"
                 : "←/→ button · Enter confirm · y/a/n quick · ↑/↓ scroll · Tab fold";
    case TextKey::ApprovalArgsHeading:
      return ru ? "Аргументы" : "Arguments";

    case TextKey::QuestionTitle:
      return ru ? "Вопрос агента" : "Agent Question";
    case TextKey::QuestionOtherLabel:
      return ru ? "Другое: " : "Other: ";
    case TextKey::BtnSubmit:
      return ru ? "Отправить" : "Submit";
    case TextKey::QuestionHintSingle:
      return ru ? "↑↓ выбор  Enter ответ  Esc отмена"
                : "↑↓ select  Enter submit  Esc cancel";
    case TextKey::QuestionHintMulti:
      return ru ? "↑↓ выбор  Space отметить  Enter ответ  Esc отмена"
                : "↑↓ select  Space toggle  Enter submit  Esc cancel";

    case TextKey::SessionsTitle:
      return ru ? "Сессии" : "Sessions";
    case TextKey::SessionsTabRecent:
      return ru ? "Недавние" : "Recent";
    case TextKey::SessionsTabTemplates:
      return ru ? "Шаблоны" : "Templates";
    case TextKey::SessionsTabSearch:
      return ru ? "Поиск" : "Search";
    case TextKey::SessionsFilterLabel:
      return ru ? "Фильтр: " : "Filter: ";
    case TextKey::SessionsNewTitleLabel:
      return ru ? "Название: " : "Title: ";
    case TextKey::SessionsSearchLabel:
      return ru ? "Запрос: " : "Query: ";
    case TextKey::SessionsEmpty:
      return ru ? "(ничего не найдено)" : "(no matches)";
    case TextKey::SessionsHint:
      return ru ? "Tab вкладка  ↑↓ выбор  Enter открыть  Esc закрыть"
                : "Tab switch  ↑↓ select  Enter open  Esc close";
    case TextKey::NoteSessionSwitchedPrefix:
      return ru ? "сессия: " : "session: ";

    case TextKey::SchedTabScheduled:
      return ru ? "План" : "Scheduled";
    case TextKey::SchedTabDeadline:
      return ru ? "Дедлайн" : "Deadline";
    case TextKey::SchedWeekdays:
      return ru ? "Пн Вт Ср Чт Пт Сб Вс" : "Mo Tu We Th Fr Sa Su";
    case TextKey::SchedTime:
      return ru ? "Время" : "Time";
    case TextKey::SchedRepeat:
      return ru ? "Повтор" : "Repeat";
    case TextKey::SchedRepeatNone:
      return ru ? "нет" : "none";

    case TextKey::AgendaUntitled:
      return ru ? "(без заголовка)" : "(untitled)";
    case TextKey::AgendaScheduledHeading:
      return ru ? "Запланировано" : "Scheduled";
    case TextKey::AgendaScheduledEmpty:
      return ru ? "Нет активных задач. Нажми ~Alt+S~ на узле, чтобы задать расписание."
                : "No active scheduled tasks. Press ~Alt+S~ on a node to schedule it.";
    case TextKey::AgendaDeadlinesHeading:
      return ru ? "Дедлайны" : "Deadlines";
    case TextKey::AgendaDeadlinesEmpty:
      return ru ? "Нет активных дедлайнов." : "No active deadlines.";
    case TextKey::AgendaNoteSuffix:
      return ru ? "заметка" : "note";

    case TextKey::LangTitle:
      return ru ? "Язык" : "Language";
    case TextKey::LangEnglish:
      return ru ? "Английский" : "English";
    case TextKey::LangRussian:
      return ru ? "Русский" : "Russian";
    case TextKey::NoteLangChanged:
      return ru ? "язык: русский" : "language: english";

    case TextKey::ProfileTitle:
      return ru ? "Профиль модели" : "Model Profile";
    case TextKey::ProfileScopeSession:
      return ru ? "Сессия" : "Session";
    case TextKey::ProfileScopeBranch:
      return ru ? "Ветка" : "Branch";
    case TextKey::ProfileEmptyHint:
      return ru ? "Профили не найдены. Добавь * Profiles в:"
                : "No profiles found. Add * Profiles in:";
    case TextKey::ProfileClearOption:
      return ru ? "(сбросить профиль)" : "(clear profile)";
    case TextKey::NoteProfileSetPrefix:
      return ru ? "профиль: " : "profile: ";
    case TextKey::NoteProfileCleared:
      return ru ? "профиль сброшен" : "profile cleared";

    case TextKey::FooterEdit:
      return ru ? "правка  Esc" : "edit  Esc";
    case TextKey::FooterEditReadOnly:
      return ru ? "правка (только чтение)  Esc" : "edit (read-only)  Esc";
    case TextKey::FooterDiskChanged:
      return ru ? "файл изменён  Alt+W" : "disk changed  Alt+W";
    case TextKey::FooterRunningWord:
      return ru ? "выполняется" : "running";
    case TextKey::FooterCancelWord:
      return ru ? "отмена" : "cancel";
    case TextKey::FooterNarrow:
      return ru ? "сужено" : "narrow";
    case TextKey::FooterNarrowHint:
      return ru ? "сужено  Alt+N" : "narrow  Alt+N";
    case TextKey::FooterFilter:
      return ru ? "фильтр" : "filter";
    case TextKey::FooterPlanMode:
      return ru ? "ПЛАН (read-only)" : "PLAN (read-only)";
    case TextKey::FooterDangerousMode:
      return ru ? "ОПАСНЫЙ (без спроса)" : "DANGEROUS (no-ask)";
    case TextKey::FooterSchedPrefix:
      return ru ? "план " : "sched ";
    case TextKey::FooterSchedDue:
      return ru ? "пора" : "due";
    case TextKey::FooterDeadlineUrgent:
      return ru ? "дедлайн!" : "deadline!";

    case TextKey::NoteReadOnly:
      return ru ? "только чтение" : "read-only";
    case TextKey::NoteUndo:
      return ru ? "отменено" : "undo";
    case TextKey::NoteRedo:
      return ru ? "повторено" : "redo";
    case TextKey::NoteNothingToUndo:
      return ru ? "нечего отменять" : "nothing to undo";
    case TextKey::NoteNothingToRedo:
      return ru ? "нечего повторять" : "nothing to redo";
    case TextKey::NoteSaved:
      return ru ? "сохранено" : "saved";
    case TextKey::NoteCancelled:
      return ru ? "отменено" : "cancelled";
    case TextKey::NoteCancelling:
      return ru ? "отмена…" : "cancelling";
    case TextKey::NoteCopied:
      return ru ? "скопировано" : "copied";
    case TextKey::NoteOpened:
      return ru ? "открыто" : "opened";
    case TextKey::NoteNoFilePath:
      return ru ? "нет пути к файлу" : "no file path";
    case TextKey::NoteCwdNotCreated:
      return ru ? "CWD не создана" : "CWD not created";
    case TextKey::NoteCwdNotDir:
      return ru ? "CWD не является директорией" : "CWD is not a directory";
    case TextKey::NoteScheduleCleared:
      return ru ? "расписание сброшено" : "schedule cleared";
    case TextKey::NoteScheduleAutoRunHint:
      return ru ? "запланировано (автозапуск только для USER/MERGE)"
                : "scheduled (auto-run: USER/MERGE only)";
    case TextKey::NoteNoScheduleToClear:
      return ru ? "расписание не задано" : "no SCHEDULED to clear";
    case TextKey::NoteScheduledPrefix:
      return ru ? "запланировано " : "scheduled ";
    case TextKey::NoteDeadlineCleared:
      return ru ? "дедлайн сброшен" : "deadline cleared";
    case TextKey::NoteNoDeadlineToClear:
      return ru ? "дедлайн не задан" : "no DEADLINE to clear";
    case TextKey::NoteDeadlinePrefix:
      return ru ? "дедлайн " : "deadline ";
    case TextKey::NoteCompacting:
      return ru ? "компакция контекста…" : "compacting context…";
    case TextKey::NoteCompacted:
      return ru ? "контекст сжат в {SUMMARY}" : "context compacted to {SUMMARY}";
    case TextKey::NoteNothingToCompact:
      return ru ? "нечего сжимать" : "nothing to compact";
    case TextKey::SummaryDefaultTitle:
      return ru ? "Сводка контекста" : "Context summary";
    case TextKey::NotePlanModeOn:
      return ru ? "режим плана вкл (только чтение)" : "plan mode on (read-only)";
    case TextKey::NotePlanModeOff:
      return ru ? "режим плана выкл" : "plan mode off";
    case TextKey::NoteDangerousModeOn:
      return ru ? "опасный режим вкл (без подтверждений)"
                : "dangerous mode on (no approval prompts)";
    case TextKey::NoteDangerousModeOff:
      return ru ? "опасный режим выкл" : "dangerous mode off";
    case TextKey::NoteNoCheckpoint:
      return ru ? "нет чекпоинта для отката" : "no file checkpoint to revert";
    case TextKey::NoteRevertedPrefix:
      return ru ? "откачено файлов: " : "reverted file(s): ";
    case TextKey::RevertConflictTitle:
      return ru ? "Файл был изменён вручную" : "File modified since model edit";
    case TextKey::RevertConflictPrompt:
      return ru ? "Перезаписать состояние из чекпоинта?" : "Overwrite with checkpoint snapshot?";
    case TextKey::BtnOverwrite:
      return ru ? "Перезаписать" : "Overwrite";
    case TextKey::NoteCancelRunningLlm:
      return ru ? "сначала отмени активный запрос LLM (Ctrl+G)"
                : "cancel running LLM first (Ctrl+G)";
    case TextKey::NoteCannotDeleteSystem:
      return ru ? "нельзя удалить узел SYSTEM" : "cannot delete SYSTEM node";
    case TextKey::NoteSubtreeContainsSystem:
      return ru ? "поддерево содержит узел SYSTEM"
                : "subtree contains SYSTEM node";
    case TextKey::NoteDeletedSingle:
      return ru ? "удалено (Ctrl+Z для отмены)" : "deleted (Ctrl+Z to undo)";
    case TextKey::NoteDeletedPrefix:
      return ru ? "удалено узлов: " : "deleted ";
    case TextKey::NoteDeletedSuffix:
      return ru ? " (Ctrl+Z для отмены)" : " nodes (Ctrl+Z to undo)";
    case TextKey::NoteMediaOn:
      return ru ? "медиа вкл" : "media on";
    case TextKey::NoteMediaOff:
      return ru ? "медиа выкл" : "media off";
    case TextKey::NoteExitThreadView:
      return ru ? "выйди из режима треда (Alt+V)" : "exit thread view (Alt+V)";
    case TextKey::NoteSelectUserOrMerge:
      return ru ? "выбери узел USER или MERGE" : "select USER or MERGE";
    case TextKey::NoteEmptyPrompt:
      return ru ? "пустой промпт" : "empty prompt";
    case TextKey::NoteMarkTwoNodes:
      return ru ? "пометь 2 узла" : "mark 2 nodes";
    case TextKey::NoteNoSrcBlock:
      return ru ? "нет блока кода" : "no src block";
    case TextKey::NoteAnchorNotFound:
      return ru ? "якорь не найден" : "anchor not found";
    case TextKey::NoteKittyRequired:
      return ru ? "требуется Kitty" : "kitty required";
    case TextKey::NoteLlmError:
      return ru ? "ошибка LLM" : "llm error";
    case TextKey::NoteInvalidPropertyKey:
      return ru ? "некорректное имя свойства" : "invalid property key";
    case TextKey::NotePropertyHint:
      return ru ? "формат: KEY=VALUE или KEY=" : "use KEY=VALUE or KEY=";
    case TextKey::NoteMultipleRunsCancelHint:
      return ru ? "активно несколько запусков — наведите курсор на нужный"
                : "multiple runs active — move cursor to target";

    case TextKey::UndoTreeTitle:
      return ru ? "Дерево правок" : "Undo Tree";
    case TextKey::UndoTreeNodesWord:
      return ru ? "узл." : "nodes";
    case TextKey::UndoTreeBranchesWord:
      return ru ? "вет." : "br";
    case TextKey::UndoTreeDiffVsParent:
      return ru ? "diff: с родителем" : "diff: vs parent";
    case TextKey::UndoTreeDiffVsEntry:
      return ru ? "diff: с исходным" : "diff: vs entry";
    case TextKey::UndoTreeDiffVsSaved:
      return ru ? "diff: с диском ★" : "diff: vs saved ★";
    case TextKey::UndoTreeDiffEmpty:
      return ru ? "(без изменений)" : "(no changes)";
    case TextKey::UndoTreeHint:
      return ru
                 ? "↑↓←→ ход · d/D diff · t время · m/r рег · s ★ · x удал · Enter/Esc"
                 : "↑↓←→ nav · d/D diff · t time · m/r reg · s ★ · x prune · Enter/Esc";
    case TextKey::UndoTreeRegisterStorePrompt:
      return ru ? "Сохранить в регистр [0-9 a-z]: " : "Store register [0-9 a-z]: ";
    case TextKey::UndoTreeRegisterJumpPrompt:
      return ru ? "Перейти к регистру [0-9 a-z]: " : "Jump to register [0-9 a-z]: ";
    case TextKey::UndoTreeRegisterStoredPrefix:
      return ru ? "регистр " : "register ";
    case TextKey::UndoTreeRegisterNotSet:
      return ru ? "регистр не задан" : "register not set";
    case TextKey::UndoTreeJumpedSaved:
      return ru ? "сохранённое состояние ★" : "saved state ★";
    case TextKey::UndoTreeNoSaved:
      return ru ? "нет сохранённого узла" : "no saved node";
    case TextKey::UndoTreePruned:
      return ru ? "ветка удалена" : "branch pruned";
    case TextKey::UndoTreePruneProtected:
      return ru ? "нельзя удалить активный/сохранённый путь"
                : "cannot prune active/saved path";
    case TextKey::UndoTreeBranchHintSuffix:
      return ru ? " вет. · Alt+Z)" : " branches · Alt+Z)";
  }
  return "";
}

const std::array<std::string_view, 12>& MonthNames(Lang lang) {
  static constexpr std::array<std::string_view, 12> kEn = {
      "January", "February", "March",     "April",   "May",      "June",
      "July",    "August",   "September", "October", "November", "December"};
  static constexpr std::array<std::string_view, 12> kRu = {
      "Январь", "Февраль", "Март",     "Апрель",  "Май",    "Июнь",
      "Июль",   "Август",  "Сентябрь", "Октябрь", "Ноябрь", "Декабрь"};
  return (lang == Lang::Ru) ? kRu : kEn;
}

std::string FormatRelativeDurationLocalized(Lang lang,
                                            std::chrono::seconds delta) {
  const bool ru = (lang == Lang::Ru);
  const bool overdue = delta.count() < 0;
  const int64_t secs = overdue ? -delta.count() : delta.count();
  std::string mag;
  if (secs < 60) {
    mag = std::to_string(std::max<int64_t>(0, secs)) + (ru ? "с" : "s");
  } else if (secs < 3600) {
    mag = std::to_string(secs / 60) + (ru ? "м" : "m");
  } else if (secs < 86400) {
    const int64_t h = secs / 3600;
    const int64_t m = (secs % 3600) / 60;
    mag = std::to_string(h) + (ru ? "ч" : "h");
    if (m > 0) {
      mag += " " + std::to_string(m) + (ru ? "м" : "m");
    }
  } else {
    const int64_t d = secs / 86400;
    const int64_t h = (secs % 86400) / 3600;
    mag = std::to_string(d) + (ru ? "д" : "d");
    if (h > 0 && d < 7) {
      mag += " " + std::to_string(h) + (ru ? "ч" : "h");
    }
  }
  if (ru) {
    return overdue ? ("просрочено " + mag) : ("через " + mag);
  }
  return overdue ? ("overdue " + mag) : ("in " + mag);
}

std::string BuildHelpOrgSource(Lang lang) {
  if (lang == Lang::Ru) {
    return R"ORG(#+TITLE: Справка orgness

Интерактивный ~.org~-документ (только чтение).
Сворачивай разделы по ~Tab~ / ~Shift+Tab~, переходи по ссылкам по ~Enter~
(возврат по ~Ctrl+O~), копируй примеры ~#+begin_src~ клавишей ~y~ / ~Alt+C~
или просто выделяй любой текст мышью (при отпускании сразу копируется в буфер).

Разделы: [[*Как устроена сессия]] · [[*Сценарии работы]] · [[*Горячие клавиши]] · [[*Инструменты, навыки, MCP и субагенты]] · [[*Конфигурация (config.org)]] · [[*Поиск и фильтрация]] · [[*Советы]]

* Как устроена сессия

Единственный источник правды — сам файл ~.org~: в нём хранятся тексты, ветки,
метаданные ~:PROPERTIES:~, чекпоинты и ссылки на вложения. Файл полностью
совместим с Emacs и любым текстовым редактором.

** Типы заголовков, статусы и строка состояния

В режиме просмотра роли показаны в фигурных скобках, а статусы — в квадратных
(в файле хранятся обычные ключевые слова; при правке ~i~ виден исходный текст):

- ~{USER}~ :: сообщение пользователя (редактируется и отправляется в LLM).
- ~{ASSISTANT}~ :: ответ модели (только чтение, чтобы история не портилась случайно; фолдинг, ссылки, откат чекпоинтов и копирование кода работают).
- ~{SYSTEM}~ :: системная инструкция для текущей ветки (или всего файла, если стоит на корневом уровне ~*~). Узлы ~SYSTEM~ защищены от удаления.
- ~{MERGE}~ :: узел объединения двух или более помеченных веток.
- ~{SUMMARY}~ :: свёрнутая точка компактификации контекста (отсекает раннюю переписку при сборке промпта, сохраняя ~{SYSTEM}~ и закреплённые ~:pin:~ узлы выше).
- ~{TOOL}~ :: свёрнутый по умолчанию контейнер ~tools (N)~ с диффами, выводом команд и ссылками на чекпоинты (~:CHECKPOINT:~) или выгруженные логи.
- Обычный заголовок без роли :: тема-контейнер или задача (~** TODO ...~). В середине ленты такие соседи пропускаются; вложенные внутрь ~{USER}~ / ~{MERGE}~ / ~{SYSTEM}~ уходят вместе с сообщением.
- Статусы ~[...]~ :: ~[THINKING]~, ~[STREAMING]~, ~[RUNNING]~, ~[WAITING]~ показывают активную работу LLM (включая живой вывод shell и ожидание ответа/подтверждения); ~[ERROR]~ подсвечивает ошибочные ответы красным текстом (они остаются видны в файле, но не попадают в контекст следующих запросов); ~[TODO]~ / ~[DONE]~ и кастомные ~#+TODO:~ работают как задачи.
- Расписание ~SCHEDULED~ :: отображается прямо в строке заголовка сразу после роли.
- Субагентские ветки :: дочерние ветки со свойством ~:SUBAGENT: t~ (свёрнуты по умолчанию, раскрываются по ~Tab~).
- Строка состояния (футер) :: показывает ~PLAN (read-only)~ в режиме плана, ~ctx X/Y (Z%) · $cost~ (заполнение окна контекста и оценку стоимости ветки), ~sched ...~ (ближайший таймер), ~deadline!~ (горящие дедлайны) и счётчик активных запросов.

** Плоская структура переписки

Чтобы длинный диалог не превращался в лесенку из десятков уровней:

- Корневые заголовки ~*~ всегда изолированы — это отдельные темы / задачи.
- На уровне ~**~ и глубже линейные реплики идут подряд *на одном уровне*.
- Вложенность появляется только при реальном ветвлении.

#+begin_src org
* Тема / задача
** USER Первый вопрос
** ASSISTANT Ответ модели
** USER Продолжение диалога (Ctrl+N)
** ASSISTANT Второй ответ
*** USER Побочное ответвление (Ctrl+B)
*** ASSISTANT Ответ в ответвлении
*** USER Вторая ветка от того же ответа (Ctrl+B)
:PROPERTIES:
:THREAD: new
:END:
** USER Возврат к основной линии
#+end_src

* Сценарии работы

** Начать или продолжить диалог

1. Выбери модель профилем через ~Alt+G~ (из ~config.org~) или отредактируй шапку ~#+...~ наверху файла (~i~ / ~Alt+E~).
2. Нажми ~Ctrl+N~ на корневом ~*~ для новой темы или на последнем ~{ASSISTANT}~ для продолжения ленты на том же уровне (нажатие ~Esc~ на пустом черновике удаляет его).
3. Отправь запрос по ~Alt+Enter~ или ~Ctrl+Enter~[fn:extkeys] (работает прямо из режима правки). После ответа модель подберёт короткий заголовок и файл автосохранится.
4. Отменить активный запрос (включая запущенных им субагентов) можно в любой момент клавишей ~Ctrl+G~ — в том числе прямо из режима редактирования, из модалки подтверждения команд или с другой ветки (если запущен один запрос).

** Автодополнение ~@файлов~ и ~/навыков~

В режиме встроенного редактирования (~i~ / ~e~):

- Введи ~@~ (в начале слова) — откроется fuzzy-подсказка файлов рабочего каталога ~#+CWD:~.
- Введи ~/~ в начале строки — откроется список встроенных команд и пользовательских навыков Org.
- Выбор пункта: ~↑~ / ~↓~, вставка: ~Tab~ или ~Enter~, закрыть список: ~Esc~.

Встроенные slash-команды (в первой строке ~{USER}~):

- ~/compact [инструкция]~ :: сжимает историю ветки в свёрнутый узел ~{SUMMARY}~ и сворачивает старые реплики.
- ~/plan [задача]~ :: запускает ход в ~Plan Mode~ (только чтение, без правок ФС и shell).
- ~/grill-me [тема]~ :: интерактивное интервью для проработки плана и снятия неясностей (с использованием ~ask_question~).
- ~/clear-thread~ :: добавляет ~:THREAD: new~ на текущий узел, начиная чистый контекст без истории соседей выше.

** Ветвление, перегенерация и объединение (MERGE)

- ~Ctrl+B~ — создать дочернюю ветку уровнем глубже; внутри неё переписка снова идёт плоско.
- ~Ctrl+N~ *в середине* ленты (~**+~) автоматически создаёт дочернюю ветку, не затирая сообщения ниже.
- Вторая и следующие ветки от одного узла автоматически получают ~:THREAD: new~ (ручное управление: ~Alt+L~ → ~THREAD=new~ / ~THREAD=~).
- Повторная отправка отредактированного ~{USER}~ (~Alt+Enter~) создаёт альтернативный ~{ASSISTANT}~ ребёнком, не смешивая его с прежним ответом.
- ~MERGE~: пометь ветки клавишей ~Space~ (или одну ~Space~, вторую курсором) и нажми ~Alt+M~ — общие предки войдут в контекст один раз.

** Профили моделей и компактификация контекста

- ~Alt+G~ открывает выбор профиля из ~* Profiles~ файла ~~/.config/orgness/config.org~ (переключение области *Сессия* / *Ветка* по ~Tab~).
- В футере отображается заполнение окна контекста ~ctx~ и стоимость ~$~ (если заданы ~CONTEXT_WINDOW~ и ~PRICE_*_PER_1M~).
- При достижении порога ~COMPACT_THRESHOLD~ (по умолчанию ~0.80~) автоматически создаётся ~{SUMMARY}~; вручную сжатие вызывается через ~/compact~.

** Безопасность: Plan Mode, права, песочница и чекпоинты

- ~Alt+U~ переключает ~Plan Mode~ (только чтение): изменяющие и shell-инструменты скрываются от модели, в футере горит ~PLAN (read-only)~. Режим также задаётся через ~/plan~ или ~:MODE: plan~.
- ~Alt+Y~ (или флаг ~--dangerous~, либо ~#+MODE: dangerous~ / ~:MODE: dangerous~) переключает ~Dangerous Mode~: команды и правки файлов выполняются без модалок подтверждения (включая ~ask:~ в ~config.org~ и субагентов), но явные ~deny:~, ~read_secret~ и защита секретов (~~/.ssh~, ~~/.gnupg~, ~.env*~, ~pass~) остаются активны. В футере горит красный индикатор ~ОПАСНЫЙ (без спроса)~.
- Перед выполнением ~write_file~, ~edit_file~, ~run_command~, ~read_secret~, ~bg_stop~, ~org_*~ и MCP-тулов с ~APPROVAL: ask~ показывается модалка подтверждения фиксированного размера со встроенным прокручиваемым и сворачиваемым Org-просмотром полной команды или диффа (~Tab~, стрелки, ~PgUp~/~PgDn~, ~y~/~Alt+C~, выделение мышью, ~Ctrl+G~ для отмены хода) и кнопками *Разрешить* (один раз), *Всегда (<узкий шаблон>)* (на сессию) или *Отклонить*.
- Секретные пути (~~/.password-store~, ~~/.ssh~, ~~/.gnupg~, ~.env*~ с проверкой симлинков) жёстко заблокированы политикой.
- Песочница ~bwrap~ (~SANDBOX: workspace~ или ~workspace-offline~) изолирует команды shell внутри ~#+CWD:~ и скрывает домашние секреты (fail-closed, если ~bwrap~ не установлен).
- Каждая правка файла моделью сохраняет SHA-256 чекпоинт в ~<сессия>.artifacts/checkpoints/~. Нажми ~Alt+R~ на узле ~{TOOL}~ или ~{ASSISTANT}~, чтобы откатить правки (при ручных изменениях файла появится подтверждение перезаписи).

** Расписание, дедлайны и задачи (TODO / SCHEDULED / DEADLINE)

- ~Alt+S~ открывает календарь и часы с вкладками *План* (~SCHEDULED~) и *Дедлайн* (~DEADLINE~) и выбором повтора (~+1d~, ~++1w~, ~.+1m~ и др.).
- Когда наступает время ~SCHEDULED~ на узле ~{USER}~ или ~{MERGE}~, запрос запускается автоматически в фоне без блокировки интерфейса; повторяющиеся задачи переносят таймер и создают новый дочерний ответ.
- ~t~ циклически переключает статус задачи (~TODO~ → ~DONE~ → снято; учитывает ~#+TODO:~).
- ~Alt+O~ открывает интерактивный обзор всех активных ~SCHEDULED~ и ~DEADLINE~ (переход к узлу по ~Enter~).

** Менеджер сессий (Alt+H)

- *Недавние* :: список последних открытых файлов (~$XDG_STATE_HOME/orgness/recent.org~) и всех ~.org~ из ~#+SESSIONS_DIR:~ с живым фильтром по мере ввода.
- *Шаблоны* :: создание новой сессии из встроенного ~blank~ или ~~/.config/orgness/templates/*.org~ с подстановкой ~{{TITLE}}~, ~{{CWD}}~, ~{{DATE}}~.
- *Поиск* :: сквозной поиск (с учётом кириллицы) по всем известным сессиям; ~Enter~ открывает нужный файл и прыгает прямо на найденный узел.
- Переключение сессии автосохраняет текущий файл (при активных запросах LLM/Babel сначала попросит отменить их).

** Babel, вложения, медиа и правка дерева

- ~Ctrl+R~ на блоке ~#+begin_src <язык>~ (~bash~, ~python3~, ~dot~, ~typescript~, ~c~, ~cpp~, ~rust~, ~go~ и др.) запускает код и подставляет ~#+RESULTS:~ (повторный ~Ctrl+R~ — отмена).
- ~Alt+A~ — прикрепить файл в ~<сессия>.artifacts/~; ~Alt+P~ — вставить PNG из буфера обмена (работает и в режиме просмотра, и прямо при редактировании; до 4 картинок до 10 МБ уходят в модель); ~Alt+I~ — переключить inline-превью.
- ~Enter~ на ссылке открывает код во встроенном ~$EDITOR~ (с ~::строка~, ~::строка:колонка~, ~::текст~), медиа — на весь экран, ~http(s)://~ — через ~xdg-open~.
- ~i~ / ~e~ — встроенная правка блока или шапки (~Esc~ сохраняет); ~Alt+E~ — внешний ~$EDITOR~; ~Alt+↑/↓/←/→~ — перемещение и уровень поддерева; ~Alt+D~ — удаление; ~Ctrl+Z~ / ~Ctrl+U~ — undo / redo.

** Дерево истории правок (undo-tree, Alt+Z)

- ~Alt+Z~ открывает справа split-панель ветвящейся истории правок в стиле Emacs с живым предпросмотром документа (работает и из режима просмотра, и из режима редактирования — при закрытии возвращает обратно).
- Навигация в дереве: ~↑~ / ~↓~ (~k~/~j~/~p~/~n~) — откат и повтор по ветке, ~←~ / ~→~ (~h~/~l~/~b~/~f~) — переключение между параллельными ветками, ~Home~ / ~End~ — к корню / листу, клик мышью — прыжок на любой узел.
- Инструменты панели: ~d~ — показать/скрыть unified diff, ~D~ — переключить базу диффа (~vs parent~ / ~vs entry~ / ~vs saved~; прокрутка ~[~ / ~]~, ~Ctrl+↑/↓~ или колесом), ~t~ — время правок, ~s~ — прыжок к сохранённой на диске точке ~★~, ~m~ / ~r~ — сохранить и перейти к регистру (~a-z~, ~0-9~), ~x~ — удалить неактивную ветку.
- ~Enter~ / ~q~ / ~Alt+Z~ применяют выбранное состояние; ~Esc~ / ~Ctrl+G~ полностью откатывают предпросмотр к состоянию на момент открытия панели.
- Хранение: история сжимается (~zstd+base64~) и сохраняется в read-only Org-drawer ~:ORGNESS_UNDO_TREE:~ прямо в шапке ~.org~-файла (скрыт в TUI и не попадает в контекст LLM, переносится вместе с файлом при переименовании).

* Горячие клавиши

** Навигация и фолдинг

| Клавиша     | Действие                                                         |
|-------------+------------------------------------------------------------------|
| ↑ / ↓       | Переместить курсор на строку вверх или вниз                      |
| Ctrl+↑ / ↓  | Прыжок к предыдущей / следующей пустой строке                    |
| ← / →       | Выбор ссылки в строке; свернуть / раскрыть; родитель / ребёнок   |
| Tab         | Свернуть или раскрыть текущий раздел, блок или drawer            |
| Shift+Tab   | Циклически свернуть / раскрыть весь документ                     |
| Enter       | Перейти по ссылке, открыть файл / медиа или свернуть узел        |
| Ctrl+O      | Вернуться назад по истории переходов (ссылки, сноски, заголовки) |
| PgUp / PgDn | Прокрутка на страницу вверх / вниз                               |
| Home / End  | Перейти в начало / конец документа                               |
| Ctrl+T      | Показать / скрыть все drawer-ы ~:THINKING:~                      |
| Ctrl+P      | Показать / скрыть все блоки ~:PROPERTIES:~                       |
| Alt+V       | Переключить вид: весь файл / активная цепочка треда              |
| Alt+N       | Сузить экран до текущего поддерева (narrow) / вернуть весь файл  |

** Диалог с LLM, ветки, задачи и безопасность

| Клавиша    | Действие                                                          |
|------------+-------------------------------------------------------------------|
| Ctrl+N     | Новый ~USER~ на том же уровне (в середине треда — вглубь)         |
| Ctrl+B     | Новое ответвление ~USER~ уровнем глубже                           |
| Alt+Enter  | Отправить ~USER~ / ~MERGE~ в LLM (работает везде)                 |
| Ctrl+Enter | Отправить ~USER~ / ~MERGE~ в LLM (в tmux нужен extended-keys)     |
| Ctrl+G     | Отменить активный запрос LLM (и субагентов; везде и в Edit Mode)  |
| Alt+G      | Выбрать профиль модели из ~config.org~ (для сессии или ветки)     |
| Alt+U      | Переключить ~Plan Mode~ (только чтение, без правок ФС и shell)    |
| Alt+Y      | Переключить ~Dangerous Mode~ (без запросов подтверждения тулов)   |
| Alt+R      | Откатить файловые чекпоинты на узле ~{TOOL}~ или ~{ASSISTANT}~    |
| Alt+L      | Задать или сбросить свойство узла (~KEY=VALUE~ или ~KEY=~)        |
| Alt+S      | Задать / сбросить ~SCHEDULED~ или ~DEADLINE~ (календарь и часы)   |
| t          | Переключить ~TODO~ / ~DONE~ статус на текущем заголовке           |
| Alt+O      | Открыть обзор запланированных задач и ~DEADLINE~                  |
| Space      | Переключить чекбокс / паузу медиа / пометить узел для ~MERGE~     |
| Alt+M      | Объединить помеченные ветки в новый узел ~MERGE~                  |
| Alt+X      | Переключить тег ~:noexport:~ (исключить узел из контекста LLM)    |
| Alt+K      | Переключить тег ~:pin:~ (закрепить узел в контексте темы/файла)   |
| F2         | Переименовать текущий заголовок                                   |

** Редактирование и дерево

| Клавиша       | Действие                                                       |
|---------------+----------------------------------------------------------------|
| i / e         | Встроенное редактирование блока или шапки файла                |
| @ / /         | В режиме правки: автодополнение файлов (~@~) и навыков (~/~)   |
| Esc           | Закрыть попап дополнения / выйти из правки / закрыть модалку   |
| Shift+стрелки | Выделить диапазон текста (в режиме редактирования)             |
| Ctrl+A        | Выделить весь редактируемый блок                               |
| Ctrl+L        | Выделить текущую строку                                        |
| Ctrl+C/X/V    | Копировать / вырезать / вставить (в режиме редактирования)     |
| Ctrl+Z        | Отменить последнее изменение (undo)                            |
| Ctrl+U        | Повторить отменённое изменение (redo)                          |
| Alt+Z         | Дерево истории правок (undo-tree; работает и в Edit Mode)      |
| Alt+E         | Редактировать текущий блок или шапку во внешнем ~$EDITOR~      |
| Alt+↑ / ↓     | Переместить поддерево выше / ниже среди соседей                |
| Alt+← / →     | Повысить / понизить уровень поддерева                          |
| Alt+D         | Удалить текущий блок / поддерево (отмена по ~Ctrl+Z~)          |
| Ctrl+S        | Сохранить ~.org~-файл (атомарно, с проверкой конфликтов)       |
| Alt+W         | Принудительно перезаписать файл при внешнем конфликте          |

** Медиа, ссылки и код

| Клавиша   | Действие                                                 |
|-----------+----------------------------------------------------------|
| Enter     | Открыть файл / медиа в модалке, URL в браузере или якорь |
| y / Alt+C | Скопировать выбранный URL или блок кода ~#+begin_src~    |
| Ctrl+R    | Запустить или отменить блок кода ~#+begin_src~ (Babel)   |
| Alt+A     | Прикрепить файл по пути                                  |
| Alt+P     | Вставить PNG из буфера обмена (в просмотре и Edit Mode)  |
| Alt+I     | Включить / выключить inline-превью медиа                 |
| Space     | Пауза / воспроизведение GIF или видео                    |
| [ / ]     | Перемотка видео на −5 / +5 секунд                        |
| m         | Выключить / включить звук видео                          |

** Мышь

| Действие             | Поведение                                                               |
|----------------------+-------------------------------------------------------------------------|
| Зажать и тянуть ЛКМ  | Выделить текст в стиле tmux: при отпускании копирует и снимает выделение |
| Колесо при выделении | Прокручивает документ и продолжает выделение; ~Esc~ отменяет выделение  |
| Клик ЛКМ (без драга) | Выбрать строку, перейти по ссылке, свернуть повторным кликом / чекбокс  |
| Колесо / скроллбар   | Прокрутка документа или модального окна                                 |

Выделение мышью работает в режиме просмотра, в read-only блоках (~{ASSISTANT}~, ~{TOOL}~) в режиме редактирования и во всех Org-модалках (подтверждение команд, справка, расписание). Копируется чистый видимый текст без направляющих ~│ ~ и без скрытых строк свёрнутых drawer-ов.

** Поиск, сессии, язык, справка и выход

| Клавиша      | Действие                                                   |
|--------------+------------------------------------------------------------|
| Ctrl+F       | Поиск по тексту (~Enter~ далее, ~Alt+Enter~ назад)         |
| Alt+F        | Sparse tree фильтр (~n~ / ~N~ по совпадениям, ~Esc~ сброс) |
| Alt+H        | Менеджер сессий (недавние, шаблоны, сквозной поиск)        |
| Alt+T        | Выбрать язык интерфейса (English / Русский)                |
| ? / F1       | Открыть / закрыть эту справку (~?~ — в режиме просмотра)   |
| Ctrl+Q / F10 | Выйти из orgness (вне редактирования также ~Ctrl+C~)       |

* Инструменты, навыки, MCP и субагенты

** Встроенные инструменты агента

- Файлы и поиск :: ~read_file~, ~list_dir~, ~grep~, ~write_file~, ~edit_file~ (работают в ~#+CWD:~, пишут unified diff и чекпоинты).
- Shell и фоновые процессы :: ~run_command~ (живой стриминг последних строк прямо в ~{ASSISTANT}~; параметр ~background: true~ запускает процесс в фоне с буфером 64 КБ), ~read_secret~ (безопасное чтение секретов/ключей, например через ~pass~: значение доступно LLM только в рамках текущего шага, а в лог ~.org~ и артефакты пишется ~*****~), ~bg_output~ (статус и вывод), ~bg_stop~ (остановка; все фоновые процессы корректно завершаются при выходе).
- Параллельное выполнение :: подряд идущие read-only вызовы (~read_file~, ~list_dir~, ~grep~, ~org_*~ чтения, ~memory_read~, ~web_*~, ~bg_output~) выполняются параллельно (до 4 одновременно) с сохранением порядка. Выводы >16 КБ автоматически выгружаются в ~.artifacts/tool-*.log~ с превью начала и конца.
- Интерактивный диалог :: ~ask_question~ открывает модалку с выбором одного или нескольких вариантов (~Space~ / ~1..9~ / ~Enter~) и полем «Другое».
- Инструменты Org-сессии :: чтение (~org_outline~, ~org_read_node~, ~org_get_branch~) и безопасные правки документа через главный поток с поддержкой undo (~org_schedule~, ~org_add_todo~, ~org_set_status~).
- Веб :: ~web_fetch~ (очистка HTML в текст + защита от SSRF включая редиректы) и ~web_search~ (бэкенды Tavily / Brave / SearXNG из ~* WebSearch~).
- Субагенты :: ~invoke_subagent~ создаёт свёрнутую дочернюю ветку ~:SUBAGENT: t~ (~:THREAD: new~ в режиме ~isolated~ или наследование ветки в ~branch~), поддерживает опциональный ~profile~ и ~readonly~, ограничивает вложенность глубиной 2 (в ~Plan Mode~ дочерние субагенты принудительно read-only) и отменяется вместе с родителем по ~Ctrl+G~.

** Инструкции (~AGENTS.org~), навыки (~skills~) и память (~memory.org~)

- ~AGENTS.org~ :: автоматически подмешивается в системный промпт из ~~/.config/orgness/AGENTS.org~ и всех ~AGENTS.org~ от корня проекта до ~#+CWD:~ (узлы с тегом ~:noexport:~ игнорируются).
- Навыки Org :: хранятся в ~~/.config/orgness/skills/*.org~ и ~<workspace>/.orgness/skills/*.org~ (либо в подкаталогах ~<имя>/SKILL.org~; проектные переопределяют глобальные). Поддерживают ~#+NAME:~, ~#+DESCRIPTION:~, ~#+MODE: plan~ и ~#+PROFILE:~. Вызываются через ~/имя~.
- Долговременная память :: ~~/.config/orgness/memory.org~ (индекс разделов автоматически попадает в системный промпт; модель читает и обновляет её инструментами ~memory_read~, ~memory_upsert~, ~memory_delete~).

** MCP-серверы и хуки автоматизации

- MCP (~* MCP~ в ~config.org~) :: поддерживает ~TRANSPORT: stdio~ (JSON-RPC 2.0 NDJSON в отдельной группе процессов, stderr в ~journald~) и ~TRANSPORT: http~ (Streamable HTTP + SSE + ~Mcp-Session-Id~ + Bearer-ключ через ~READ_API_KEY_COMMAND~). Тулы регистрируются как ~mcp__<сервер>__<тул>~ и проходят через ~PolicyEngine~ (~APPROVAL: ask | readonly | auto~).
- Хуки (~* Hooks~ в ~config.org~) :: события ~pre_tool~, ~post_tool~, ~on_approval~, ~on_finish~, ~on_schedule~. Получают JSON на ~stdin~ и переменные ~ORGNESS_*~ (никогда не получают API-ключи). Синхронный ~pre_tool~ с кодом выхода ~2~ блокирует вызов тула; ~ASYNC: true~ запускает хук в фоне без зомби-процессов.

* Конфигурация (config.org)

** Глобальный конфиг (~~/.config/orgness/config.org~)

Перечитывается автоматически при изменении на диске (нажми ~y~ на блоке, чтобы скопировать):

#+begin_src org
#+PROFILE: deepseek
#+LANG: ru
#+SESSIONS_DIR: ~/sessions

* Profiles
** deepseek
:PROPERTIES:
:PROVIDER: deepseek
:BASE_URL: https://api.deepseek.com/v1
:MODEL: deepseek-reasoner
:READ_API_KEY_COMMAND: pass show ai/deepseek/key
:CONTEXT_WINDOW: 128000
:COMPACT_THRESHOLD: 0.80
:PRICE_INPUT_PER_1M: 0.55
:PRICE_OUTPUT_PER_1M: 2.19
:PRICE_CACHE_READ_PER_1M: 0.14
:SANDBOX: workspace
:END:

** claude-sonnet
:PROPERTIES:
:PROVIDER: anthropic
:MODEL: claude-sonnet-4-20250514
:READ_API_KEY_COMMAND: pass show ai/anthropic/key
:CONTEXT_WINDOW: 200000
:THINKING_BUDGET: 8000
:END:

* Permissions
- allow: read_file, list_dir, grep, org_outline, org_read_node, org_get_branch
- allow: run_command "git status*", "git diff*", "ctest*"
- ask: write_file, edit_file, run_command
- deny: run_command "rm -rf*"

* WebSearch
:PROPERTIES:
:PROVIDER: tavily
:READ_API_KEY_COMMAND: pass show ai/tavily/key
:END:

* MCP
** docs
:PROPERTIES:
:TRANSPORT: stdio
:COMMAND: npx -y @modelcontextprotocol/server-filesystem /path/to/docs
:APPROVAL: readonly
:END:

* Hooks
** notify-done
:PROPERTIES:
:EVENT: on_finish
:ASYNC: true
:COMMAND: notify-send "orgness" "Done ($ORGNESS_STATUS)"
:END:
#+end_src

** Шапка ~.org~-файла и наследование свойств

Пример шапки сессии:

#+begin_src org
#+TITLE: Моя сессия
#+CWD: /path/to/project
#+PROFILE: deepseek
#+end_src

Настройки наследуются *строго по дереву звёздочек* (~узел → родитель → шапка → профиль из config.org~).
Разовое переопределение на ~{USER}~ через ~Alt+L~ действует только на этот ход и его подветки;
свойство на корне ~*~ задаёт модель для всей темы.

- ~PROFILE~ :: имя пресета из ~* Profiles~ в ~config.org~ (или ~Alt+G~).
- ~CWD~ :: рабочая директория для файловых тулов, ссылок и Babel (по умолчанию ~$(pwd)~; предложит создать отсутствующий путь).
- ~PROVIDER~, ~BASE_URL~, ~MODEL~ :: провайдер (~openai~, ~anthropic~, ~deepseek~ или OpenAI-совместимый), URL (не наследуется через границу провайдера) и модель.
- ~READ_API_KEY_COMMAND~ :: shell-команда чтения ключа (~none~ отключает авторизацию). Кэшируется только в памяти, не сохраняется и не логируется.
- ~TEMPERATURE~, ~MAX_TOKENS~, ~THINKING_BUDGET~, ~REASONING_EFFORT~, ~MAX_TOOL_STEPS~ :: параметры генерации и цикла инструментов (~MAX_TOOL_STEPS=0~ — без ограничений).
- ~CONTEXT_WINDOW~, ~COMPACT_THRESHOLD~, ~PRICE_INPUT_PER_1M~, ~PRICE_OUTPUT_PER_1M~, ~PRICE_CACHE_READ_PER_1M~, ~PRICE_CACHE_WRITE_PER_1M~ :: расчёт индикатора контекста, стоимости и порога авто-сжатия.
- ~SANDBOX~ :: режим песочницы ~bwrap~ (~none~, ~workspace~, ~workspace-offline~).
- ~MODE~ :: ~plan~ включает ~Plan Mode~ (только чтение), ~dangerous~ — ~Dangerous Mode~ (без подтверждений), ~normal~ — обычный режим для файла или ветки.
- ~SCHEDULE_TOOLS~ :: политика прав при автозапуске по ~SCHEDULED~ (~ask~, ~readonly~ или ~auto~).
- ~MERGE_MODE~ :: ~branch~ (отдельные ветки целиком) или ~leaf~ (только конечные узлы).
- ~SYSTEM~, ~THREAD~ :: системный промпт и изоляция ветки (~THREAD: new~).

** Надёжность сети и кэширование

- При временных ошибках HTTP (~408~, ~429~, ~5xx~, ~529~) или обрыве до начала стрима выполняются автоматические повторы с экспоненциальной задержкой и учётом ~Retry-After~ (отменяются по ~Ctrl+G~).
- Для ~anthropic~ автоматически проставляются ephemeral ~cache_control~ брейкпоинты (system, инструменты, история) и учитываются ~CACHE_READ_TOKENS~ / ~CACHE_WRITE_TOKENS~.
- При открытии файла зависшие узлы ~running~ / ~waiting~ после аварийного выхода автоматически восстанавливаются.

* Поиск и фильтрация

- Обычный поиск (~Ctrl+F~) :: ищет подстроку в текущем файле; ~Enter~ — следующее совпадение, ~Alt+Enter~ — предыдущее, ~Esc~ — закрыть.
- Sparse tree (~Alt+F~) :: сворачивает всё лишнее, оставляя подходящие ветки (пробел = логическое «И»):
  - ~:tag~ — фильтр по тегу заголовка.
  - ~s:todo~, ~s:done~, ~s:running~, ~s:error~ — фильтр по статусу.
  - ~r:user~, ~r:assistant~, ~r:system~, ~r:merge~, ~r:summary~ — фильтр по роли.
  - ~"точная фраза"~ — поиск фразы с пробелами.
  - ~-условие~ — исключение (например, ~-s:done~ или ~-:archive~).
  - ~n~ / ~N~ — переход по совпадениям, ~Esc~ — восстановить прежние свёртки.
- Сквозной поиск (~Alt+H~ → *Поиск*) :: ищет по всем недавним сессиям и файлам в ~#+SESSIONS_DIR:~ и открывает файл прямо на найденном узле.

* Советы

- Ошибочные ответы LLM остаются видимыми в ~.org~ как красные узлы ~{ASSISTANT} [ERROR]~, но автоматически исключаются из контекста следующих запросов. Внутренние read-only вызовы сессии (~org_outline~, ~org_read_node~, ~org_get_branch~) в ~.org~ не пишутся. Диагностика пишется в ~journald~: ~journalctl -t orgness -f~ (уровень задаётся ~ORGNESS_LOG~).
- Тег ~:pin:~ (~Alt+K~) закрепляет узел внутри корневой темы ~*~ (или на весь файл, если стоит на корне ~*~) и сохраняет его при компактификации ~{SUMMARY}~; ~:noexport:~ (~Alt+X~) имеет приоритет над ~:pin:~.
- В полноэкранном окне медиа (~Enter~ на картинке / GIF / видео): ~Space~ — пауза, ~[ / ]~ — перемотка ±5 с, ~m~ — звук, ~Esc~ / ~Enter~ / ~q~ или клик вне окна — закрыть.
- Закрыть эту справку можно клавишами ~Esc~, ~?~, ~q~, ~F1~ или кликом мышью за её пределами.

[fn:extkeys] Внутри ~tmux~ комбинация ~Ctrl+Enter~ требует включить extended keys (~set -s extended-keys on~ и ~set -as terminal-features 'xterm*:extkeys'~). ~Alt+Enter~ работает без дополнительной настройки.
)ORG";
  }

  return R"ORG(#+TITLE: orgness Help

Read-only interactive ~.org~ document.
Fold sections with ~Tab~ / ~Shift+Tab~, follow links with ~Enter~ (go back
with ~Ctrl+O~), copy ~#+begin_src~ examples with ~y~ / ~Alt+C~, or drag with
the mouse to copy any text tmux-style on release.

Sections: [[*Session Structure]] · [[*Workflows]] · [[*Keybindings]] · [[*Tools, Skills, Memory, MCP & Subagents]] · [[*Configuration (config.org & File Header)]] · [[*Search and Filtering]] · [[*Tips]]

* Session Structure

The ~.org~ file itself is the single source of truth for text, branches,
~:PROPERTIES:~ metadata, checkpoints, and attachment links. It stays fully
compatible with Emacs and any plain-text editor.

** Headline Roles, Statuses, and Status Bar

In preview mode roles render in braces and statuses in brackets (the raw file
keeps standard unbracketed keywords, revealed while editing with ~i~):

- ~{USER}~ :: user prompt (editable and sendable to the LLM).
- ~{ASSISTANT}~ :: model reply (read-only so conversation history is not altered accidentally; folding, links, checkpoint revert, and code copy still work).
- ~{SYSTEM}~ :: system instruction scoped to the enclosing branch (or file-wide when placed at root level ~*~). ~SYSTEM~ nodes are protected from deletion.
- ~{MERGE}~ :: combines two or more marked branches into one context.
- ~{SUMMARY}~ :: collapsed context compaction checkpoint (cuts off earlier dialogue turns while preserving ~{SYSTEM}~ and ~:pin:~ nodes above it).
- ~{TOOL}~ :: collapsed-by-default ~tools (N)~ group holding unified diffs, command output, checkpoint IDs (~:CHECKPOINT:~), and offloaded log links.
- Plain heading (no role) :: topic container or task (e.g. ~** TODO ...~). Skipped as siblings mid-thread; included with the message when nested under ~{USER}~ / ~{MERGE}~ / ~{SYSTEM}~.
- Statuses ~[...]~ :: ~[THINKING]~, ~[STREAMING]~, ~[RUNNING]~, ~[WAITING]~ show live LLM state (including live shell streaming and pending approvals/questions); ~[ERROR]~ highlights failed replies in red (kept visible in the file while excluded from future LLM context); ~[TODO]~ / ~[DONE]~ and custom ~#+TODO:~ act as task states.
- Inline ~SCHEDULED~ :: rendered directly on the headline row right after the role.
- Subagent branches :: child branches tagged with ~:SUBAGENT: t~ (collapsed by default; expand with ~Tab~).
- Footer status bar :: shows ~PLAN (read-only)~ when Plan Mode is active, ~ctx X/Y (Z%) · $cost~ (branch context usage and estimated cost), ~sched ...~ (next scheduled timer), ~deadline!~ (urgent deadlines), and active run count.

** Linear Thread Layout

To keep long conversations flat instead of deeply nested staircases:

- Root ~*~ headings are isolated independent topics.
- At level ~**~ and deeper, consecutive turns sit side by side *at the same level*.
- Extra indentation is added only when you branch.

#+begin_src org
* Topic / task
** USER First prompt
** ASSISTANT Model reply
** USER Follow-up (Ctrl+N)
** ASSISTANT Second reply
*** USER Side branch (Ctrl+B)
*** ASSISTANT Branch reply
*** USER Second branch from the same reply (Ctrl+B)
:PROPERTIES:
:THREAD: new
:END:
** USER Back on the main thread
#+end_src

* Workflows

** Start or continue a conversation

1. Pick a model profile via ~Alt+G~ (from ~config.org~) or edit the file header ~#+...~ at the top (~i~ / ~Alt+E~).
2. Press ~Ctrl+N~ on a root ~*~ for a new topic, or on the last ~{ASSISTANT}~ to continue flat at the same level (pressing ~Esc~ on an empty draft deletes it).
3. Submit with ~Alt+Enter~ or ~Ctrl+Enter~[fn:extkeys] (works directly from edit mode). On completion the model generates a concise title and the file auto-saves.
4. Cancel the active request (cascading to any spawned subagents) at any time with ~Ctrl+G~ — works directly from edit mode, from the approval modal, or from any branch when a single run is active.

** Inline ~@file~ and ~/skill~ autocomplete

While inline editing (~i~ / ~e~):

- Type ~@~ (at a word boundary) to open fuzzy workspace file completion under ~#+CWD:~.
- Type ~/~ at the start of a line to open built-in slash commands and Org skills.
- Navigate with ~↑~ / ~↓~, accept with ~Tab~ or ~Enter~, dismiss with ~Esc~.

Built-in slash commands (first line of a ~{USER}~ node):

- ~/compact [instruction]~ :: summarizes the branch into a collapsed ~{SUMMARY}~ checkpoint and folds older turns.
- ~/plan [task]~ :: runs the turn in read-only ~Plan Mode~ (no file writes or shell commands).
- ~/grill-me [topic]~ :: runs an interactive design interview using ~ask_question~ to resolve ambiguities before building.
- ~/clear-thread~ :: adds ~:THREAD: new~ on the current node to start a fresh context without prior siblings.

** Branch, re-run, and merge (MERGE)

- ~Ctrl+B~ opens a child branch one level deeper; replies inside it continue flat again.
- ~Ctrl+N~ *mid-thread* (level ~**+~) automatically branches deeper so later turns stay intact.
- Second and subsequent branches from the same parent automatically get ~:THREAD: new~ (set/clear manually via ~Alt+L~ → ~THREAD=new~ / ~THREAD=~).
- Editing and re-sending an earlier ~{USER}~ (~Alt+Enter~) inserts an alternative ~{ASSISTANT}~ as a child without mixing peer replies.
- ~MERGE~: mark branches with ~Space~ (or one with ~Space~ and cursor on the second) and press ~Alt+M~; shared ancestors are included once without duplication.

** Model profiles and context compaction

- ~Alt+G~ opens the profile picker from ~* Profiles~ in ~~/.config/orgness/config.org~ (press ~Tab~ to switch *Session* vs *Branch* scope).
- The footer shows branch context usage ~ctx~ and estimated ~$cost~ when ~CONTEXT_WINDOW~ and ~PRICE_*_PER_1M~ are configured.
- Reaching ~COMPACT_THRESHOLD~ (default ~0.80~) automatically inserts a ~{SUMMARY}~ checkpoint; trigger manually anytime with ~/compact~.

** Safety: Plan Mode, permissions, sandbox, and checkpoints

- ~Alt+U~ toggles ~Plan Mode~ (read-only): mutating and shell tools are hidden from the model and the footer displays ~PLAN (read-only)~. Also triggered via ~/plan~ or ~:MODE: plan~.
- ~Alt+Y~ (or CLI ~--dangerous~, or ~#+MODE: dangerous~ / ~:MODE: dangerous~) toggles ~Dangerous Mode~: mutating tools, shell commands, and subagents execute without approval prompts (bypassing ~ask:~ rules in ~config.org~), while explicit ~deny:~ rules, ~read_secret~, and built-in secret guards (~~/.ssh~, ~~/.gnupg~, ~.env*~, ~pass~) remain enforced. The footer highlights ~DANGEROUS (no-ask)~ in red.
- Mutating tools (~write_file~, ~edit_file~, ~run_command~, ~read_secret~, ~bg_stop~, ~org_*~, and ~APPROVAL: ask~ MCP tools) open a fixed-size approval modal with an embedded scrollable/foldable Org view of the full command or diff (~Tab~, arrows, ~PgUp~/~PgDn~, ~y~/~Alt+C~, mouse drag-copy, ~Ctrl+G~ to cancel the run) plus *Allow* (once), *Always (<narrow pattern>)* (for this session), or *Deny*.
- Sensitive paths (~~/.password-store~, ~~/.ssh~, ~~/.gnupg~, ~.env*~ with symlink resolution) are hard-denied by ~PolicyEngine~.
- Bubblewrap sandbox (~SANDBOX: workspace~ or ~workspace-offline~) confines shell commands to ~#+CWD:~ and masks home secret directories (fail-closed if ~bwrap~ is missing).
- Every model file edit saves a SHA-256 checkpoint under ~<session>.artifacts/checkpoints/~. Press ~Alt+R~ on a ~{TOOL}~ or ~{ASSISTANT}~ node to revert edits (prompts before overwriting manually modified files).

** Scheduling, deadlines, and tasks (TODO / SCHEDULED / DEADLINE)

- ~Alt+S~ opens the calendar & clock modal with *Scheduled* and *Deadline* tabs plus repeaters (~+1d~, ~++1w~, ~.+1m~, etc.).
- When a ~SCHEDULED~ timestamp on a ~{USER}~ or ~{MERGE}~ node becomes due, it triggers automatically in the background without blocking the TUI; repeating tasks advance the timestamp and create a child reply.
- ~t~ cycles task keywords (~TODO~ → ~DONE~ → none; respects ~#+TODO:~).
- ~Alt+O~ opens the interactive overview of all active ~SCHEDULED~ and ~DEADLINE~ nodes (press ~Enter~ to jump).

** Multi-session manager (Alt+H)

- *Recent* :: MRU list (~$XDG_STATE_HOME/orgness/recent.org~) merged with all ~.org~ files in ~#+SESSIONS_DIR:~, filtered live as you type.
- *Templates* :: creates a new session from built-in ~blank~ or ~~/.config/orgness/templates/*.org~ expanding ~{{TITLE}}~, ~{{CWD}}~, ~{{DATE}}~.
- *Search* :: cross-session full-text search (ASCII & Cyrillic case-folding); ~Enter~ opens the file and jumps directly to the matching node.
- Switching auto-saves the current document (prompts you to cancel first if an LLM or Babel run is active).

** Babel, attachments, media, and tree editing

- ~Ctrl+R~ on a ~#+begin_src <lang>~ block (~bash~, ~python3~, ~dot~, ~typescript~, ~c~, ~cpp~, ~rust~, ~go~, etc.) executes code and writes ~#+RESULTS:~ (press ~Ctrl+R~ again to cancel).
- ~Alt+A~ attaches a file into ~<session>.artifacts/~; ~Alt+P~ pastes a PNG from the clipboard (works in both view mode and edit mode; up to 4 images, 10 MB each, sent automatically); ~Alt+I~ toggles inline previews.
- ~Enter~ on links opens code in embedded ~$EDITOR~ (~::line~, ~::line:col~, ~::search~), media fullscreen, and ~http(s)://~ via ~xdg-open~.
- ~i~ / ~e~ inline-edits the current node or header (~Esc~ commits); ~Alt+E~ opens external ~$EDITOR~; ~Alt+↑/↓/←/→~ moves/promotes/demotes subtrees; ~Alt+D~ deletes; ~Ctrl+Z~ / ~Ctrl+U~ undo / redo.

** Branching undo history (undo-tree, Alt+Z)

- ~Alt+Z~ opens the Emacs-style branching undo-tree visualizer on the right split-pane with live document preview (works from both view mode and edit mode, auto-committing and restoring edit mode on close).
- Graph navigation: ~↑~ / ~↓~ (~k~/~j~/~p~/~n~) undo/redo along the branch, ~←~ / ~→~ (~h~/~l~/~b~/~f~) switch sibling branches, ~Home~ / ~End~ jump to root/leaf, mouse click jumps directly to any node.
- Pane controls: ~d~ toggle unified diff, ~D~ cycle diff base (~vs parent~ / ~vs entry~ / ~vs saved~; scroll with ~[~ / ~]~, ~Ctrl+↑/↓~, or mouse wheel), ~t~ toggle timestamps, ~s~ jump to saved-on-disk node ~★~, ~m~ / ~r~ store or jump to register (~a-z~, ~0-9~), ~x~ prune an inactive branch.
- ~Enter~ / ~q~ / ~Alt+Z~ keep the selected state; ~Esc~ / ~Ctrl+G~ abort and restore the document as it was before opening the pane.
- Storage: compressed (~zstd+base64~) inside a read-only ~:ORGNESS_UNDO_TREE:~ Org-drawer in the ~.org~ preamble (hidden from the TUI and LLM context; travels with the file on rename/move).

* Keybindings

** Navigation and Folding

| Key         | Action                                                      |
|-------------+-------------------------------------------------------------|
| ↑ / ↓       | Move cursor up or down one line                             |
| Ctrl+↑ / ↓  | Jump to previous / next blank line                          |
| ← / →       | Cycle links on line; fold / unfold; jump to parent / child  |
| Tab         | Toggle fold on current heading, block, or drawer            |
| Shift+Tab   | Cycle global document visibility                            |
| Enter       | Follow link, open file / media, or toggle fold              |
| Ctrl+O      | Jump back through navigation history                        |
| PgUp / PgDn | Scroll one page up / down                                   |
| Home / End  | Jump to start / end of document                             |
| Ctrl+T      | Toggle all ~:THINKING:~ drawers                             |
| Ctrl+P      | Toggle all ~:PROPERTIES:~ drawers                           |
| Alt+V       | Toggle full file / active thread chain view                 |
| Alt+N       | Narrow view to current subtree / widen back to full file    |

** LLM Dialogue, Branches, Tasks, and Safety

| Key        | Action                                                       |
|------------+--------------------------------------------------------------|
| Ctrl+N     | New sibling ~USER~ (branches deeper mid-thread)              |
| Ctrl+B     | New child ~USER~ branch one level deeper                     |
| Alt+Enter  | Send ~USER~ / ~MERGE~ to the LLM (works everywhere)          |
| Ctrl+Enter | Send ~USER~ / ~MERGE~ to the LLM (needs extended-keys in tmux) |
| Ctrl+G     | Cancel active LLM run (and subagents; anywhere & in Edit Mode) |
| Alt+G      | Pick a model profile from ~config.org~ (session or branch)   |
| Alt+U      | Toggle ~Plan Mode~ (read-only, disables mutating tools)      |
| Alt+Y      | Toggle ~Dangerous Mode~ (skip tool approval prompts)         |
| Alt+R      | Revert file checkpoint(s) on a ~{TOOL}~ / ~{ASSISTANT}~ node |
| Alt+L      | Set or remove node property (~KEY=VALUE~ or ~KEY=~)          |
| Alt+S      | Set or clear ~SCHEDULED~ / ~DEADLINE~ (calendar & clock)     |
| t          | Cycle ~TODO~ / ~DONE~ status on the current heading          |
| Alt+O      | Open scheduled tasks and ~DEADLINE~ overview                 |
| Space      | Toggle checkbox / media playback / mark node for ~MERGE~     |
| Alt+M      | Merge marked branches into a new ~MERGE~ node                |
| Alt+X      | Toggle ~:noexport:~ tag (exclude node from LLM context)      |
| Alt+K      | Toggle ~:pin:~ tag (pin node in topic or file context)       |
| F2         | Rename current heading                                       |

** Editing and Tree

| Key          | Action                                                   |
|--------------+----------------------------------------------------------|
| i / e        | Inline edit current block or file header                 |
| @ / /        | In edit mode: autocomplete workspace files (~@~) / skills (~/~) |
| Esc          | Dismiss completion popup / exit edit / close modal       |
| Shift+arrows | Select text range (in edit mode)                         |
| Ctrl+A       | Select entire editable block                             |
| Ctrl+L       | Select current line                                      |
| Ctrl+C/X/V   | Copy / cut / paste (in edit mode)                        |
| Ctrl+Z       | Undo last change                                         |
| Ctrl+U       | Redo undone change                                       |
| Alt+Z        | Open branching undo-tree visualizer (view & edit mode)   |
| Alt+E        | Edit current block or header in external ~$EDITOR~       |
| Alt+↑ / ↓    | Move subtree up / down among siblings                    |
| Alt+← / →    | Promote / demote subtree level                           |
| Alt+D        | Delete current block / subtree (undo with ~Ctrl+Z~)      |
| Ctrl+S       | Save ~.org~ file atomically (with conflict detection)    |
| Alt+W        | Force overwrite file after an external conflict          |

** Media, Links, and Code

| Key       | Action                                             |
|-----------+----------------------------------------------------|
| Enter     | Open file / media modal, URL in browser, or anchor |
| y / Alt+C | Copy selected URL or ~#+begin_src~ code block      |
| Ctrl+R    | Run or cancel ~#+begin_src~ block (Babel)          |
| Alt+A     | Attach file by path                                |
| Alt+P     | Paste PNG from clipboard (view & edit mode)        |
| Alt+I     | Toggle inline media previews                       |
| Space     | Pause / resume GIF or video                        |
| [ / ]     | Seek video −5 / +5 seconds                         |
| m         | Mute / unmute video audio                          |

** Mouse

| Action              | Behavior                                                               |
|---------------------+------------------------------------------------------------------------|
| Left-drag           | Tmux-style select: copies to clipboard and clears highlight on release |
| Wheel while dragging | Scrolls document and extends selection; ~Esc~ cancels selection       |
| Plain left-click    | Select row, follow link, toggle fold on same row, or toggle checkbox   |
| Wheel / scrollbar   | Scroll document or modal pane                                          |

Mouse drag-copy works in view mode, on read-only blocks (~{ASSISTANT}~, ~{TOOL}~) in edit mode, and inside Org modals (approval, help, agenda). It copies clean visible text without indent guides (~│ ~) or hidden folded drawer lines.

** Search, Sessions, Language, Help, and Quit

| Key          | Action                                                 |
|--------------+--------------------------------------------------------|
| Ctrl+F       | Search text (~Enter~ next, ~Alt+Enter~ previous)       |
| Alt+F        | Sparse tree filter (~n~ / ~N~ matches, ~Esc~ clear)    |
| Alt+H        | Session manager (recent, templates, cross-search)      |
| Alt+T        | Switch interface language (English / Russian)          |
| ? / F1       | Open / close this help (~?~ in preview mode)           |
| Ctrl+Q / F10 | Quit orgness (~Ctrl+C~ also quits outside edit mode)   |

* Tools, Skills, Memory, MCP & Subagents

** Built-in Agent Tools

- Files & search :: ~read_file~, ~list_dir~, ~grep~, ~write_file~, ~edit_file~ (confined to ~#+CWD:~, returning unified diffs and recording checkpoints).
- Shell & background processes :: ~run_command~ (streams live output tail directly inside ~{ASSISTANT}~; ~background: true~ launches a managed background process with a 64 KB ring buffer), ~read_secret~ (reads secrets/tokens e.g. via ~pass~ with explicit approval; returns the value to the LLM for the active turn only while logging ~*****~ in ~.org~ and scrubbing follow-up tool logs), ~bg_output~ (inspect status/logs), ~bg_stop~ (terminate; all background processes stop cleanly on exit).
- Parallel execution :: contiguous policy-allowed read-only calls (~read_file~, ~list_dir~, ~grep~, read-only ~org_*~, ~memory_read~, ~web_*~, ~bg_output~) run concurrently (up to 4 threads) while preserving exact call order. Outputs >16 KB automatically offload to ~.artifacts/tool-*.log~ with head+tail preview.
- Interactive questions :: ~ask_question~ opens a TUI modal with single/multi-select choices (~Space~ / ~1..9~ / ~Enter~) plus a free-form "Other" input.
- Org session tools :: read-only inspection (~org_outline~, ~org_read_node~, ~org_get_branch~) and main-thread-synchronized mutations with undo (~org_schedule~, ~org_add_todo~, ~org_set_status~).
- Web :: ~web_fetch~ (HTML-to-text cleanup + redirect-aware SSRF defense) and ~web_search~ (Tavily / Brave / SearXNG via ~* WebSearch~).
- Subagents :: ~invoke_subagent~ spawns a collapsed child branch (~:SUBAGENT: t~, ~:THREAD: new~ for ~isolated~ or parent history for ~branch~), supports ~profile~ and ~readonly~, caps nesting at depth 2 (forced read-only when parent is in Plan Mode), and cascades ~Ctrl+G~ cancellation.

** Instructions (~AGENTS.org~), Org Skills, and Memory (~memory.org~)

- ~AGENTS.org~ :: automatically injected into the system prompt from ~~/.config/orgness/AGENTS.org~ plus every ~AGENTS.org~ walking up from ~#+CWD:~ (headings tagged ~:noexport:~ are skipped).
- Org skills :: discovered from ~~/.config/orgness/skills/*.org~ and ~<workspace>/.orgness/skills/*.org~ (or ~<name>/SKILL.org~; project overrides global). Supports ~#+NAME:~, ~#+DESCRIPTION:~, ~#+MODE: plan~, and ~#+PROFILE:~. Invoke with ~/name~.
- Long-term memory :: ~~/.config/orgness/memory.org~ (section index injected automatically; model uses ~memory_read~, ~memory_upsert~, ~memory_delete~).

** MCP Servers and Shell Hooks

- MCP (~* MCP~ in ~config.org~) :: supports ~TRANSPORT: stdio~ (NDJSON JSON-RPC 2.0 in an isolated process group, stderr routed to ~journald~) and ~TRANSPORT: http~ (Streamable HTTP + SSE + ~Mcp-Session-Id~ + Bearer auth via ~READ_API_KEY_COMMAND~). Discovered tools register dynamically as ~mcp__<server>__<tool>~ under ~PolicyEngine~ (~APPROVAL: ask | readonly | auto~).
- Hooks (~* Hooks~ in ~config.org~) :: events ~pre_tool~, ~post_tool~, ~on_approval~, ~on_finish~, ~on_schedule~. Receive JSON on ~stdin~ and ~ORGNESS_*~ metadata env vars (never API keys). A synchronous ~pre_tool~ hook exiting with code ~2~ blocks the tool call; ~ASYNC: true~ runs detached without zombies.

* Configuration (config.org & File Header)

** Global Config (~~/.config/orgness/config.org~)

Hot-reloaded automatically on modification (press ~y~ on the block to copy):

#+begin_src org
#+PROFILE: deepseek
#+LANG: en
#+SESSIONS_DIR: ~/sessions

* Profiles
** deepseek
:PROPERTIES:
:PROVIDER: deepseek
:BASE_URL: https://api.deepseek.com/v1
:MODEL: deepseek-reasoner
:READ_API_KEY_COMMAND: pass show ai/deepseek/key
:CONTEXT_WINDOW: 128000
:COMPACT_THRESHOLD: 0.80
:PRICE_INPUT_PER_1M: 0.55
:PRICE_OUTPUT_PER_1M: 2.19
:PRICE_CACHE_READ_PER_1M: 0.14
:SANDBOX: workspace
:END:

** claude-sonnet
:PROPERTIES:
:PROVIDER: anthropic
:MODEL: claude-sonnet-4-20250514
:READ_API_KEY_COMMAND: pass show ai/anthropic/key
:CONTEXT_WINDOW: 200000
:THINKING_BUDGET: 8000
:END:

* Permissions
- allow: read_file, list_dir, grep, org_outline, org_read_node, org_get_branch
- allow: run_command "git status*", "git diff*", "ctest*"
- ask: write_file, edit_file, run_command
- deny: run_command "rm -rf*"

* WebSearch
:PROPERTIES:
:PROVIDER: tavily
:READ_API_KEY_COMMAND: pass show ai/tavily/key
:END:

* MCP
** docs
:PROPERTIES:
:TRANSPORT: stdio
:COMMAND: npx -y @modelcontextprotocol/server-filesystem /path/to/docs
:APPROVAL: readonly
:END:

* Hooks
** notify-done
:PROPERTIES:
:EVENT: on_finish
:ASYNC: true
:COMMAND: notify-send "orgness" "Done ($ORGNESS_STATUS)"
:END:
#+end_src

** Session ~.org~ Header and Inheritance

Example session header:

#+begin_src org
#+TITLE: My session
#+CWD: /path/to/project
#+PROFILE: deepseek
#+end_src

Settings inherit *strictly along the structural heading tree* (~node → parent → header → config.org profile~).
Overriding a property on a ~{USER}~ turn via ~Alt+L~ affects only that turn and its subtree;
setting it on a root ~*~ switches the model for that entire topic.

- ~PROFILE~ :: preset name from ~* Profiles~ in ~config.org~ (or pick via ~Alt+G~).
- ~CWD~ :: working directory for file tools, relative links, and Babel (defaults to ~$(pwd)~; prompts to create missing paths).
- ~PROVIDER~, ~BASE_URL~, ~MODEL~ :: provider (~openai~, ~anthropic~, ~deepseek~, or OpenAI-compatible), API URL (isolated across provider boundaries), and model name.
- ~READ_API_KEY_COMMAND~ :: shell command returning the API key (~none~ disables auth). Cached only in memory; never persisted or logged.
- ~TEMPERATURE~, ~MAX_TOKENS~, ~THINKING_BUDGET~, ~REASONING_EFFORT~, ~MAX_TOOL_STEPS~ :: generation and tool-loop settings (~MAX_TOOL_STEPS=0~ means unlimited).
- ~CONTEXT_WINDOW~, ~COMPACT_THRESHOLD~, ~PRICE_INPUT_PER_1M~, ~PRICE_OUTPUT_PER_1M~, ~PRICE_CACHE_READ_PER_1M~, ~PRICE_CACHE_WRITE_PER_1M~ :: drives the footer context gauge, cost estimate, and auto-compaction threshold.
- ~SANDBOX~ :: Bubblewrap isolation mode (~none~, ~workspace~, ~workspace-offline~).
- ~MODE~ :: ~plan~ enables read-only ~Plan Mode~, ~dangerous~ enables no-prompt ~Dangerous Mode~, and ~normal~ restores interactive prompts for a session or branch.
- ~SCHEDULE_TOOLS~ :: approval policy for mutating tools during ~SCHEDULED~ runs (~ask~, ~readonly~, or ~auto~).
- ~MERGE_MODE~ :: ~branch~ (full distinct branches) or ~leaf~ (leaf nodes only).
- ~SYSTEM~, ~THREAD~ :: system prompt and branch context isolation (~THREAD: new~).

** Reliability and Prompt Caching

- Transient HTTP errors (~408~, ~429~, ~5xx~, ~529~) and pre-stream drops automatically retry with exponential backoff + jitter and respect ~Retry-After~ (cancellable via ~Ctrl+G~).
- ~anthropic~ automatically adds ephemeral ~cache_control~ breakpoints (system, tools, history prefix) and tracks ~CACHE_READ_TOKENS~ / ~CACHE_WRITE_TOKENS~.
- Interrupted ~running~ / ~waiting~ nodes left behind by an unclean exit are automatically recovered on startup.

* Search and Filtering

- Incremental search (~Ctrl+F~) :: finds substrings in the current file; ~Enter~ for next match, ~Alt+Enter~ for previous, ~Esc~ to close.
- Sparse tree (~Alt+F~) :: folds everything except matching branches (space = logical AND):
  - ~:tag~ — match headline tag.
  - ~s:todo~, ~s:done~, ~s:running~, ~s:error~ — match status.
  - ~r:user~, ~r:assistant~, ~r:system~, ~r:merge~, ~r:summary~ — match role.
  - ~"exact phrase"~ — match phrase containing spaces.
  - ~-term~ — negate predicate (e.g. ~-s:done~ or ~-:archive~).
  - ~n~ / ~N~ — jump across matching nodes; ~Esc~ restores prior folds.
- Cross-session search (~Alt+H~ → *Search*) :: searches across recent sessions and ~#+SESSIONS_DIR:~ and jumps directly to the matching node.

* Tips

- Failed LLM replies stay visible in ~.org~ as red ~{ASSISTANT} [ERROR]~ nodes while being excluded from future LLM context. Internal read-only session calls (~org_outline~, ~org_read_node~, ~org_get_branch~) are kept out of ~.org~. Inspect full logs via ~journalctl -t orgness -f~ (set level with ~ORGNESS_LOG~).
- Tag ~:pin:~ (~Alt+K~) pins a node across its root ~*~ topic (or file-wide on a root ~*~) and preserves it across ~{SUMMARY}~ compactions; ~:noexport:~ (~Alt+X~) overrides ~:pin:~.
- Inside fullscreen media (~Enter~ on image / GIF / video): ~Space~ pause, ~[ / ]~ seek ±5s, ~m~ mute, ~Esc~ / ~Enter~ / ~q~ or click outside to close.
- Close this help modal with ~Esc~, ~?~, ~q~, ~F1~, or by clicking outside.

[fn:extkeys] Inside ~tmux~, ~Ctrl+Enter~ requires extended keys (~set -s extended-keys on~ and ~set -as terminal-features 'xterm*:extkeys'~). ~Alt+Enter~ works out of the box.
)ORG";
}

}  // namespace orgness::ui
