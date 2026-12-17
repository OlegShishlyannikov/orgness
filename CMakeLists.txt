cmake_minimum_required(VERSION 3.20)
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

project(orgness
  VERSION 0.1.0
  LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(ORGNESS_BUILD_TESTS "Build Catch2 unit tests" ON)
option(ORGNESS_ENABLE_SANITIZERS "Enable AddressSanitizer, LeakSanitizer, and UndefinedBehaviorSanitizer" OFF)
option(ORGNESS_ENABLE_PROFILING "Enable gperftools CPU profiler (libprofiler) with frame pointers" OFF)

add_library(orgness_sanitizers INTERFACE)
if(ORGNESS_ENABLE_SANITIZERS)
  set(ORGNESS_SANITIZER_LOG_DIR "${CMAKE_BINARY_DIR}/sanitizer-logs")
  file(MAKE_DIRECTORY "${ORGNESS_SANITIZER_LOG_DIR}")
  target_compile_options(orgness_sanitizers INTERFACE
    -fsanitize=address,undefined,float-divide-by-zero
    -fno-omit-frame-pointer
    -fno-optimize-sibling-calls
    -g
  )
  target_link_options(orgness_sanitizers INTERFACE
    -fsanitize=address,undefined,float-divide-by-zero
  )
  target_compile_definitions(orgness_sanitizers INTERFACE
    ORGNESS_SANITIZERS_ENABLED=1
  )
endif()

add_library(orgness_profiling INTERFACE)
if(ORGNESS_ENABLE_PROFILING)
  if(ORGNESS_ENABLE_SANITIZERS)
    message(WARNING "ORGNESS_ENABLE_PROFILING combined with ORGNESS_ENABLE_SANITIZERS distorts CPU profiles.")
  endif()
  find_library(ORGNESS_GPERFTOOLS_PROFILER NAMES profiler REQUIRED)
  find_path(ORGNESS_GPERFTOOLS_INCLUDE_DIR NAMES gperftools/profiler.h REQUIRED)
  set(ORGNESS_PROFILE_OUTPUT_DIR "${CMAKE_BINARY_DIR}/profiles")
  file(MAKE_DIRECTORY "${ORGNESS_PROFILE_OUTPUT_DIR}")
  target_compile_options(orgness_profiling INTERFACE
    -fno-omit-frame-pointer
    -g
  )
endif()

include(FetchContent)

# ── Boost.PFR (hybrid: prefer system header, fallback to FetchContent) ────────
find_path(ORGNESS_SYSTEM_BOOST_PFR_INCLUDE_DIR
  NAMES boost/pfr.hpp
)
if(ORGNESS_SYSTEM_BOOST_PFR_INCLUDE_DIR)
  add_library(orgness_pfr INTERFACE)
  target_include_directories(orgness_pfr SYSTEM INTERFACE
    "${ORGNESS_SYSTEM_BOOST_PFR_INCLUDE_DIR}"
  )
else()
  FetchContent_Declare(
    boost_pfr
    URL https://github.com/boostorg/pfr/archive/refs/tags/2.2.0.tar.gz
    URL_HASH SHA256=89365702c785c6b06b35bd09019800f091532944a4d3020d97b97111270e5e46
  )
  FetchContent_MakeAvailable(boost_pfr)
  add_library(orgness_pfr INTERFACE)
  target_include_directories(orgness_pfr SYSTEM INTERFACE
    "${boost_pfr_SOURCE_DIR}/include"
  )
endif()
add_library(orgness::pfr ALIAS orgness_pfr)

# ── FTXUI-kitty ───────────────────────────────────────────────────────────────
set(FTXUI_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_MODULES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS_FUZZER OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TERMINAL ON CACHE BOOL "" FORCE)
set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(FTXUI_QUIET ON CACHE BOOL "" FORCE)

FetchContent_Declare(
  ftxui_kitty
  GIT_REPOSITORY https://github.com/OlegShishlyannikov/FTXUI-kitty.git
  GIT_TAG eb46e842c1e431e92d562fae826477c7036920b2
)
FetchContent_MakeAvailable(ftxui_kitty)

# ── ftxui-org (pulls tree-sitter, tree-sitter-org, SDL3 via FetchContent) ─────
set(FTXUI_ORG_BUILD_MEDIA ON CACHE BOOL "" FORCE)

FetchContent_Declare(
  ftxui_org
  GIT_REPOSITORY https://github.com/OlegShishlyannikov/ftxui-org.git
  GIT_TAG 1228bf9f6b05d231f36954187513580007d821b2
)
FetchContent_MakeAvailable(ftxui_org)

if(ORGNESS_ENABLE_SANITIZERS)
  if(TARGET ftxui-org)
    target_link_libraries(ftxui-org PRIVATE orgness_sanitizers)
  endif()
  if(TARGET ftxui-org-media)
    target_link_libraries(ftxui-org-media PRIVATE orgness_sanitizers)
  endif()
endif()

# ── spdlog ────────────────────────────────────────────────────────────────────
set(SPDLOG_USE_STD_FORMAT ON CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
  spdlog
  URL https://github.com/gabime/spdlog/archive/refs/tags/v1.17.0.tar.gz
  URL_HASH SHA256=d8862955c6d74e5846b3f580b1605d2428b11d97a410d86e2fb13e857cd3a744
)
FetchContent_MakeAvailable(spdlog)

# ── nlohmann_json ─────────────────────────────────────────────────────────────
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
  nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
  URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
)
FetchContent_MakeAvailable(nlohmann_json)

# ── libcurl ───────────────────────────────────────────────────────────────────
set(_orgness_had_shared FALSE)
if(DEFINED BUILD_SHARED_LIBS)
  set(_orgness_had_shared TRUE)
  set(_orgness_saved_shared "${BUILD_SHARED_LIBS}")
endif()
set(_orgness_had_testing FALSE)
if(DEFINED BUILD_TESTING)
  set(_orgness_had_testing TRUE)
  set(_orgness_saved_testing "${BUILD_TESTING}")
endif()

set(BUILD_SHARED_LIBS OFF)
set(BUILD_TESTING OFF)
set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_LIBCURL_DOCS OFF CACHE BOOL "" FORCE)
set(BUILD_MISC_DOCS OFF CACHE BOOL "" FORCE)
set(ENABLE_CURL_MANUAL OFF CACHE BOOL "" FORCE)
set(CURL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
set(CURL_ENABLE_EXPORT_TARGET OFF CACHE BOOL "" FORCE)
set(HTTP_ONLY ON CACHE BOOL "" FORCE)
set(CURL_USE_OPENSSL ON CACHE BOOL "" FORCE)
set(CURL_USE_LIBSSH2 OFF CACHE BOOL "" FORCE)
set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
set(CURL_BROTLI OFF CACHE BOOL "" FORCE)
set(CURL_ZSTD OFF CACHE BOOL "" FORCE)
set(CURL_DISABLE_LDAP ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_LDAPS ON CACHE BOOL "" FORCE)

FetchContent_Declare(
  curl
  URL https://github.com/curl/curl/releases/download/curl-8_24_0/curl-8.24.0.tar.xz
  URL_HASH SHA256=fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174
)
FetchContent_MakeAvailable(curl)

if(_orgness_had_shared)
  set(BUILD_SHARED_LIBS "${_orgness_saved_shared}")
else()
  unset(BUILD_SHARED_LIBS)
endif()
if(_orgness_had_testing)
  set(BUILD_TESTING "${_orgness_saved_testing}")
else()
  unset(BUILD_TESTING)
endif()

# ── System C libraries ────────────────────────────────────────────────────────
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(LIBMAGIC REQUIRED IMPORTED_TARGET libmagic)
pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
add_library(orgness_zstd INTERFACE)
pkg_check_modules(ZSTD QUIET IMPORTED_TARGET libzstd)
if(ZSTD_FOUND)
  target_link_libraries(orgness_zstd INTERFACE PkgConfig::ZSTD)
else()
  find_package(zstd CONFIG QUIET)
  if(TARGET zstd::libzstd_shared)
    target_link_libraries(orgness_zstd INTERFACE zstd::libzstd_shared)
  elseif(TARGET zstd::libzstd_static)
    target_link_libraries(orgness_zstd INTERFACE zstd::libzstd_static)
  else()
    find_library(ORGNESS_ZSTD_LIB NAMES zstd REQUIRED)
    find_path(ORGNESS_ZSTD_INCLUDE NAMES zstd.h REQUIRED)
    target_include_directories(orgness_zstd INTERFACE "${ORGNESS_ZSTD_INCLUDE}")
    target_link_libraries(orgness_zstd INTERFACE "${ORGNESS_ZSTD_LIB}")
  endif()
endif()

# ── Layer 1: orgness_util (zero dependencies on org/llm/ui) ───────────────────
add_library(orgness_util STATIC
  src/util/atomic_fs.cpp
  src/util/checkpoints.cpp
  src/util/codec.cpp
  src/util/diff.cpp
  src/util/file_kind.cpp
  src/util/hooks.cpp
  src/util/log.cpp
  src/util/subprocess.cpp
  src/util/text.cpp
)
target_include_directories(orgness_util PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(orgness_util
  PUBLIC
    orgness_sanitizers
    orgness_profiling
    orgness::pfr
    nlohmann_json::nlohmann_json
    spdlog::spdlog_header_only
    Threads::Threads
  PRIVATE
    PkgConfig::LIBMAGIC
    PkgConfig::SYSTEMD
    orgness_zstd
)
target_compile_definitions(orgness_util PUBLIC
  SPDLOG_USE_STD_FORMAT
)
target_compile_options(orgness_util PRIVATE
  -Wall -Wextra -Wpedantic
)

# ── Layer 2: orgness_org (depends strictly on orgness_util) ───────────────────
add_library(orgness_org STATIC
  src/org/artifacts.cpp
  src/org/dialogue.cpp
  src/org/doc_history.cpp
  src/org/doc_history_io.cpp
  src/org/document.cpp
  src/org/escape.cpp
  src/org/mutate.cpp
  src/org/parser.cpp
  src/org/schedule.cpp
  src/org/sparse_filter.cpp
  src/org/timestamp.cpp
  src/org/tool_nodes.cpp
  src/util/babel.cpp
)
target_link_libraries(orgness_org PUBLIC
  orgness_util
)
target_compile_options(orgness_org PRIVATE
  -Wall -Wextra -Wpedantic
)

# ── Layer 3: orgness_llm (depends strictly on orgness_org) ────────────────────
add_library(orgness_llm STATIC
  src/llm/anthropic_provider.cpp
  src/llm/bg_process.cpp
  src/llm/config.cpp
  src/llm/context.cpp
  src/llm/file_tools.cpp
  src/llm/global_config.cpp
  src/llm/hooks_config.cpp
  src/llm/http_stream.cpp
  src/llm/instructions.cpp
  src/llm/mcp_client.cpp
  src/llm/openai_provider.cpp
  src/llm/org_tools.cpp
  src/llm/policy.cpp
  src/llm/runner.cpp
  src/llm/runner_worker.cpp
  src/llm/sandbox.cpp
  src/llm/search_tools.cpp
  src/llm/shell_tools.cpp
  src/llm/sse.cpp
  src/llm/subagents.cpp
  src/llm/web_tools.cpp
)
target_link_libraries(orgness_llm PUBLIC
  orgness_org
  CURL::libcurl
)
target_compile_options(orgness_llm PRIVATE
  -Wall -Wextra -Wpedantic
)

# ── Layer 4: orgness_ui (depends strictly on orgness_llm + FTXUI) ─────────────
add_library(orgness_ui STATIC
  src/ui/background_timers.cpp
  src/ui/doc_view_controller.cpp
  src/ui/doc_view_inline_edit.cpp
  src/ui/doc_view_mutations.cpp
  src/ui/doc_view_navigation.cpp
  src/ui/editor_controller.cpp
  src/ui/ftxui_factories.cpp
  src/ui/i18n.cpp
  src/ui/llm_bridge.cpp
  src/ui/llm_bridge_drain.cpp
  src/ui/llm_bridge_schedule.cpp
  src/ui/media_controller.cpp
  src/ui/modal.cpp
  src/ui/modals/approval_question_modals.cpp
  src/ui/modals/confirm_modals.cpp
  src/ui/modals/help_agenda_modals.cpp
  src/ui/modals/media_editor_modals.cpp
  src/ui/modals/profile_lang_modals.cpp
  src/ui/modals/schedule_modal.cpp
  src/ui/modals/sessions_modal.cpp
  src/ui/platform_io.cpp
  src/ui/session_manager.cpp
  src/ui/undo_tree_pane.cpp
  src/ui/viewer_app.cpp
  src/ui/viewer_app_events.cpp
  src/ui/viewer_app_modals.cpp
)
target_link_libraries(orgness_ui PUBLIC
  orgness_llm
  ftxui-kitty::ftxui-kitty
  ftxui-kitty::term
  ftxui-org::ftxui-org
  ftxui-org::media
)
target_compile_options(orgness_ui PRIVATE
  -Wall -Wextra -Wpedantic
)

add_executable(orgness
  src/main.cpp
)
target_link_libraries(orgness PRIVATE orgness_ui)
if(ORGNESS_ENABLE_SANITIZERS)
  target_compile_definitions(orgness PRIVATE
    ORGNESS_SANITIZER_LOG_DIR="${ORGNESS_SANITIZER_LOG_DIR}"
  )
endif()
if(ORGNESS_ENABLE_PROFILING)
  target_include_directories(orgness SYSTEM PRIVATE
    "${ORGNESS_GPERFTOOLS_INCLUDE_DIR}"
  )
  target_link_libraries(orgness PRIVATE
    "${ORGNESS_GPERFTOOLS_PROFILER}"
  )
  target_compile_definitions(orgness PRIVATE
    ORGNESS_PROFILING_ENABLED=1
    ORGNESS_PROFILE_OUTPUT_DIR="${ORGNESS_PROFILE_OUTPUT_DIR}"
  )
endif()
target_compile_options(orgness PRIVATE
  -Wall -Wextra -Wpedantic
)

if(ORGNESS_BUILD_TESTS)
  enable_testing()

  set(CATCH_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
  set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    Catch2
    URL https://github.com/catchorg/Catch2/archive/refs/tags/v3.16.1.tar.gz
    URL_HASH SHA256=d16bd1b8b2364918bd472cb216394acb93bde6784890df0d91bccfb3f28d777d
  )
  FetchContent_MakeAvailable(Catch2)
  list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
  include(Catch)

  add_executable(orgness_tests
    tests/test_atomic_fs_subprocess.cpp
    tests/test_babel.cpp
    tests/test_file_kind.cpp
    tests/test_ftxui_media.cpp
    tests/test_ftxui_org.cpp
    tests/test_global_config.cpp
    tests/test_i18n.cpp
    tests/test_instructions.cpp
    tests/test_llm_core.cpp
    tests/test_org_dialogue.cpp
    tests/test_org_parser.cpp
    tests/test_phase5.cpp
    tests/test_phase6.cpp
    tests/test_policy_sandbox.cpp
    tests/test_reflect.cpp
    tests/test_schedule.cpp
    tests/test_session_manager.cpp
    tests/test_sparse_filter.cpp
    tests/test_ui_architecture.cpp
    tests/test_undo_tree.cpp
  )
  if(ORGNESS_ENABLE_SANITIZERS)
    target_sources(orgness_tests PRIVATE tests/sanitizer_defaults.cpp)
  endif()
  target_link_libraries(orgness_tests PRIVATE
    orgness_ui
    orgness_zstd
    Catch2::Catch2WithMain
  )
  target_compile_definitions(orgness_tests PRIVATE
    ORGNESS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
  )
  target_compile_options(orgness_tests PRIVATE
    -Wall -Wextra -Wpedantic
  )
  catch_discover_tests(orgness_tests)
endif()
