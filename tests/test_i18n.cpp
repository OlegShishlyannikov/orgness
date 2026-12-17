#include <catch2/catch_test_macros.hpp>

#include "org/document.hpp"
#include "org/parser.hpp"
#include "ui/i18n.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace {

std::filesystem::path MakeTempLangPath(const std::string& tag) {
  auto base = std::filesystem::temp_directory_path() /
              ("orgness_test_i18n_" + std::to_string(::getpid()) + "_" + tag);
  std::filesystem::remove_all(base);
  return base / "nested" / "lang";
}

struct ScopedRemoveDir {
  std::filesystem::path dir;
  ~ScopedRemoveDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

}  // namespace

TEST_CASE("i18n language parsing and persistence default to English",
          "[i18n]") {
  using orgness::ui::Lang;
  using orgness::ui::LangCode;
  using orgness::ui::LoadSavedLang;
  using orgness::ui::ParseLangCode;
  using orgness::ui::SaveLang;

  CHECK(LangCode(Lang::En) == "en");
  CHECK(LangCode(Lang::Ru) == "ru");

  CHECK(ParseLangCode("en") == Lang::En);
  CHECK(ParseLangCode("EN\n") == Lang::En);
  CHECK(ParseLangCode("en_US.UTF-8") == Lang::En);
  CHECK(ParseLangCode("ru") == Lang::Ru);
  CHECK(ParseLangCode("  ru-RU \r\n") == Lang::Ru);
  CHECK_FALSE(ParseLangCode("").has_value());
  CHECK_FALSE(ParseLangCode("de").has_value());

  const auto path = MakeTempLangPath("roundtrip");
  ScopedRemoveDir guard{path.parent_path().parent_path()};

  CHECK(LoadSavedLang(path) == Lang::En);

  std::string err;
  REQUIRE(SaveLang(Lang::Ru, path, &err));
  CHECK(err.empty());
  CHECK(LoadSavedLang(path) == Lang::Ru);

  REQUIRE(SaveLang(Lang::En, path, &err));
  CHECK(LoadSavedLang(path) == Lang::En);

  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "invalid\n";
  }
  CHECK(LoadSavedLang(path) == Lang::En);
}

TEST_CASE("i18n translations, months, relative durations, and help differ",
          "[i18n]") {
  using orgness::ui::BuildHelpOrgSource;
  using orgness::ui::FormatRelativeDurationLocalized;
  using orgness::ui::Lang;
  using orgness::ui::MonthNames;
  using orgness::ui::TextKey;
  using orgness::ui::Tr;

  CHECK(Tr(Lang::En, TextKey::LangTitle) == "Language");
  CHECK(Tr(Lang::En, TextKey::LangEnglish) == "English");
  CHECK(Tr(Lang::En, TextKey::LangRussian) == "Russian");
  CHECK(Tr(Lang::Ru, TextKey::LangTitle) == "Язык");
  CHECK(Tr(Lang::Ru, TextKey::LangEnglish) == "Английский");
  CHECK(Tr(Lang::Ru, TextKey::LangRussian) == "Русский");

  const auto& en_months = MonthNames(Lang::En);
  const auto& ru_months = MonthNames(Lang::Ru);
  for (size_t i = 0; i < 12; ++i) {
    CHECK_FALSE(en_months[i].empty());
    CHECK_FALSE(ru_months[i].empty());
    CHECK(en_months[i] != ru_months[i]);
  }

  CHECK(FormatRelativeDurationLocalized(Lang::En, std::chrono::minutes(14)) !=
        FormatRelativeDurationLocalized(Lang::Ru, std::chrono::minutes(14)));
  CHECK(FormatRelativeDurationLocalized(Lang::En, std::chrono::hours(-2)) !=
        FormatRelativeDurationLocalized(Lang::Ru, std::chrono::hours(-2)));

  const std::string help_en = BuildHelpOrgSource(Lang::En);
  const std::string help_ru = BuildHelpOrgSource(Lang::Ru);
  CHECK(help_en.find("#+TITLE: orgness Help") != std::string::npos);
  CHECK(help_ru.find("#+TITLE: Справка orgness") != std::string::npos);

  for (const std::string* doc_str : {&help_en, &help_ru}) {
    const auto parsed = orgness::org::ParseOrg(*doc_str);
    CHECK(parsed.root_ids.size() >= 7);
    for (const char* token :
         {"Alt+T", "Alt+G", "Alt+U", "Alt+Y", "Alt+Z", "Alt+R", "Alt+H",
          "Alt+S", "Alt+O", "{SUMMARY}", "[ERROR]", ":ORGNESS_UNDO_TREE:",
          "AGENTS.org", "memory.org", "config.org", "read_secret",
          "invoke_subagent", "ask_question", "web_fetch", "web_search",
          "bg_output", "org_schedule", "bwrap", "/compact", "/grill-me",
          "tmux"}) {
      INFO("missing token in help: " << token);
      CHECK(doc_str->find(token) != std::string::npos);
    }
  }
  // Verify top-of-page section links resolve to actual headings in both languages.
  const auto doc_en = orgness::org::ParseOrg(help_en);
  for (const char* heading :
       {"Session Structure", "Workflows", "Keybindings",
        "Tools, Skills, Memory, MCP & Subagents",
        "Configuration (config.org & File Header)", "Search and Filtering",
        "Tips"}) {
    CHECK_FALSE(orgness::org::FindHeadingByLinkTarget(doc_en, heading).empty());
  }
  const auto doc_ru = orgness::org::ParseOrg(help_ru);
  for (const char* heading :
       {"Как устроена сессия", "Сценарии работы", "Горячие клавиши",
        "Инструменты, навыки, MCP и субагенты",
        "Конфигурация (config.org)", "Поиск и фильтрация", "Советы"}) {
    CHECK_FALSE(orgness::org::FindHeadingByLinkTarget(doc_ru, heading).empty());
  }
}
