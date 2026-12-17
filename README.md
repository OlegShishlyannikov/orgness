# orgness

A terminal-native LLM agent and branching conversation workbench where plain Emacs **Org-mode** (`.org`) files are the single source of truth.

Built in C++23 on [FTXUI-kitty](https://github.com/OlegShishlyannikov/FTXUI-kitty) and [ftxui-org](https://github.com/OlegShishlyannikov/ftxui-org), `orgness` turns ordinary `.org` documents into interactive, git-friendly, multi-branch AI workspaces with inline Kitty graphics, 2D LaTeX math, Tree-sitter syntax highlighting, Org Babel execution, MCP servers, subagents, and Bubblewrap sandboxing.

![orgness workspace showing Kitty inline graphics, Unicode Org tables, 2D LaTeX math, checklists, and Tree-sitter C++ highlighting](docs/screenshots/workspace.png)

## Screenshots

| Branching, `{MERGE}` Synthesis & `SCHEDULED` Tasks | Interactive Profile Picker (`Alt+G`) |
| --- | --- |
| ![Branching and MERGE](docs/screenshots/branches-merge.png) | ![Model profile picker modal](docs/screenshots/profile-picker.png) |

| Calendar & Clock Scheduling Modal (`Alt+S`) |
| --- |
| ![Schedule and deadline calendar modal](docs/screenshots/schedule-calendar.png) |

## Features

### Org-Mode as the Single Source of Truth
- **100% plain-text `.org` files** — compatible with Emacs, Neovim, and any text editor or Git workflow.
- **Flat linear threads with explicit branching** — consecutive turns stay at the same heading level; branch deeper on demand (`Ctrl+B`) or isolate contexts with `:THREAD: new`.
- **DAG branch merging (`{MERGE}`)** — mark two or more branches (`Space`) and synthesize them (`Alt+M`) while deduplicating shared ancestors.
- **Context management** — `:pin:` (`Alt+K`) keeps crucial nodes across compactions, `:noexport:` (`Alt+X`) excludes nodes from prompts, and `{SUMMARY}` checkpoints compact long threads automatically at `COMPACT_THRESHOLD` or manually via `/compact`.

### Rich Terminal UI (`ftxui-org` + `FTXUI-kitty`)
- **Tree-sitter Org & code highlighting** — incremental Org parsing plus syntax highlighting inside `#+begin_src <lang>` blocks and unified `diff` tool outputs.
- **Readable formatting** — vertical `org-indent` guides, collapsible `:PROPERTIES:` / `:THINKING:` / `{TOOL}` drawers, Unicode box-drawing Org tables, interactive checkboxes `[X]` with progress cookies `[2/3]`, and 2D Unicode LaTeX math (`$...$` / `$$...$$`).
- **Inline Kitty Graphics media** — renders attached PNG/JPEG/WebP/GIF/MP4/WebM files directly in the terminal via FFmpeg + SDL3 audio (`Space` play/pause, `[` / `]` seek, `m` mute, `Enter` fullscreen).
- **Inline & embedded editing** — edit blocks in-place (`i`) with undo/redo and `@file` / `/skill` fuzzy autocomplete, or jump straight into `$EDITOR` inside an embedded terminal (`Alt+E` / `Enter` on `file:` links with `::line:col`).

### Multi-Provider LLM Engine
- Supports **OpenAI**, **Anthropic** (with automatic ephemeral `cache_control` prompt caching), **DeepSeek**, and any OpenAI-compatible local/remote server (e.g. Ollama, vLLM, llama.cpp).
- **Tree-scoped configuration inheritance** (`node → parent → file header → config.org profile`) with isolated provider/host boundaries and `READ_API_KEY_COMMAND` secret resolution (cached in memory only, never written to `.org` or logs).
- Live footer metrics for context window usage, estimated session/branch cost, active runs, and upcoming schedules.
- Automatic retries with exponential backoff + `Retry-After` handling, plus crash recovery for interrupted nodes.

### Agentic Tools, Safety & Extensibility
- **Workspace & shell tools** — `read_file`, `list_dir`, `grep`, `write_file`, `edit_file`, streaming `run_command`, secret-safe `read_secret` (masks `.org` logs as `*****` and scrubs echoed secrets across the run and child subagents), and managed background processes (`bg_output`, `bg_stop`). Contiguous read-only calls run in parallel (up to 4 threads); large outputs offload to `<session>.artifacts/`.
- **Checkpoints, Plan Mode & Dangerous Mode** — every model file edit saves a SHA-256 checkpoint revertible with `Alt+R`; `Plan Mode` (`Alt+U`, `/plan`, or `MODE: plan`) restricts the model to read-only inspection; `Dangerous Mode` (`--dangerous`, `Alt+Y`, or `MODE: dangerous`) skips tool approval prompts while keeping explicit `deny:` rules and secret-path guards active.
- **Policy & Bubblewrap sandbox** — allow/ask/deny rules in `config.org`, hard-denied secret paths (`~/.ssh`, `~/.gnupg`, `~/.password-store`, `.env*`), and optional `bwrap` isolation (`SANDBOX: workspace` or `workspace-offline`).
- **Interactive questions & subagents** — `ask_question` opens TUI multiple-choice dialogs (including `/grill-me`), and `invoke_subagent` spawns collapsible `:SUBAGENT: t` child branches with cascading `Ctrl+G` cancellation.
- **Web, Org, Memory, Skills, MCP & Hooks** — `web_fetch` (with SSRF defense), `web_search` (Tavily / Brave / SearXNG), `org_*` session tools, `AGENTS.org` instructions, `/skill` Org skills, `memory.org`, **MCP servers** (`stdio` and Streamable `http`), and shell lifecycle hooks (`pre_tool`, `post_tool`, `on_approval`, `on_finish`, `on_schedule`).
- **Org productivity** — Org Babel execution (`Ctrl+R`), `SCHEDULED` / `DEADLINE` calendar with background auto-triggers and repeaters (`Alt+S`, `Alt+O`), sparse tree filtering (`Alt+F`), multi-session manager with templates & cross-session search (`Alt+H`), and English / Russian UI (`Alt+T`).

## Building from Source

### System Prerequisites

All portable C/C++ dependencies ([FTXUI-kitty](https://github.com/OlegShishlyannikov/FTXUI-kitty), [ftxui-org](https://github.com/OlegShishlyannikov/ftxui-org), `Boost.PFR`, `tree-sitter`, `tree-sitter-org`, `SDL3`, `spdlog`, `nlohmann_json`, `curl`, `Catch2`) are fetched automatically via CMake `FetchContent` (system `Boost.PFR` is used when installed).

You only need a C++23 compiler (GCC 14+ or Clang 18+), CMake >= 3.20, `pkg-config`, OpenSSL, and the following system C libraries:
- `libmagic` (`file`)
- `libsystemd`
- `libzstd` (`zstd`)
- `libvterm`
- FFmpeg (`libavformat`, `libavcodec`, `libswscale`, `libswresample`, `libavutil`)
- *(Optional runtime)* `bubblewrap` (`bwrap`) for `SANDBOX: workspace` / `workspace-offline`

**Arch Linux / Manjaro:**
```bash
sudo pacman -S cmake ninja pkgconf openssl file systemd-libs zstd libvterm ffmpeg bubblewrap
```

**Debian / Ubuntu:**
```bash
sudo apt install cmake ninja-build pkg-config libssl-dev libmagic-dev libsystemd-dev libzstd-dev \
  libvterm-dev libavformat-dev libavcodec-dev libswscale-dev libswresample-dev libavutil-dev bubblewrap
```

### Configure, Build & Test

```bash
git clone https://github.com/OlegShishlyannikov/orgness.git
cd orgness

cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# Run unit tests (skipping optional local demo.org fixture tests if not present)
ctest --test-dir build --output-on-failure
```

Pass `-DORGNESS_BUILD_TESTS=OFF` if you want to skip fetching Catch2 and building `orgness_tests`.

Optional diagnostic CMake flags:
- `-DORGNESS_ENABLE_SANITIZERS=ON` — builds with ASan + LSan + UBSan (writing reports to `<build>/sanitizer-logs/` when errors occur).
- `-DORGNESS_ENABLE_PROFILING=ON` — links gperftools `libprofiler` and enables `--profile <path>` (default `<build>/profiles/orgness.<pid>.prof`).

## Usage

```bash
orgness [file.org] [--no-kitty] [--dangerous] [--debug-keys] [--help]
```

- Opening a non-existent `.org` path initializes a fresh session pre-filled with `#+CWD:` and your default `#+PROFILE:`.
- `--no-kitty` disables Kitty Graphics Protocol output for terminals without Kitty image support.
- `--dangerous` starts in `Dangerous Mode` (auto-approves mutating tools and commands without prompting, while still enforcing `deny:` rules and built-in secret guards).
- Diagnostics are logged to `journald`: `journalctl -t orgness -f` (control verbosity with `ORGNESS_LOG=debug`).

### Global Configuration (`~/.config/orgness/config.org`)

`config.org` is hot-reloaded whenever modified on disk:

```org
#+PROFILE: claude-sonnet
#+LANG: en
#+SESSIONS_DIR: ~/sessions

* Profiles
** claude-sonnet
:PROPERTIES:
:PROVIDER: anthropic
:MODEL: claude-sonnet-4-20250514
:READ_API_KEY_COMMAND: pass show ai/anthropic/key
:CONTEXT_WINDOW: 200000
:COMPACT_THRESHOLD: 0.80
:PRICE_INPUT_PER_1M: 3.00
:PRICE_OUTPUT_PER_1M: 15.00
:PRICE_CACHE_READ_PER_1M: 0.30
:THINKING_BUDGET: 8000
:SANDBOX: workspace
:END:

** deepseek
:PROPERTIES:
:PROVIDER: deepseek
:BASE_URL: https://api.deepseek.com/v1
:MODEL: deepseek-reasoner
:READ_API_KEY_COMMAND: pass show ai/deepseek/key
:CONTEXT_WINDOW: 128000
:END:

* Permissions
- allow: read_file, list_dir, grep, org_outline, org_read_node, org_get_branch
- allow: run_command "git status*", "git diff*", "ctest*"
- ask: write_file, edit_file, run_command
- deny: run_command "rm -rf*"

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
```

## Keybindings

Press `?` or `F1` inside `orgness` at any time for the full interactive Org-mode manual.

| Key | Action |
| --- | --- |
| `Tab` / `Shift+Tab` | Fold current heading/block/drawer · Cycle global visibility |
| `Ctrl+N` / `Ctrl+B` | New `USER` turn (flat) · New child `USER` branch |
| `Alt+Enter` / `Ctrl+Enter` | Submit `USER` or `MERGE` node to the LLM |
| `Ctrl+G` | Cancel active LLM request and spawned subagents |
| `Space` / `Alt+M` | Mark branches (or toggle checkbox/playback) · Create `MERGE` node |
| `i` / `Alt+E` | Inline edit (`@` file & `/` skill completion) · Edit in `$EDITOR` |
| `Alt+G` / `Alt+L` | Pick model profile (Session / Branch) · Edit node property |
| `Alt+U` / `Alt+Y` / `Alt+R` | Toggle `Plan Mode` (read-only) · Toggle `Dangerous Mode` (no-ask) · Revert checkpoint |
| `Alt+S` / `Alt+O` / `t` | Schedule/deadline calendar · Schedule overview · Cycle `TODO`/`DONE` |
| `Ctrl+R` / `y` | Run `#+begin_src` block (Org Babel) · Copy code block or URL |
| `Alt+A` / `Alt+P` / `Alt+I` | Attach file · Paste clipboard PNG · Toggle inline media previews |
| `Ctrl+F` / `Alt+F` | Incremental search · Sparse tree filter (`:tag`, `r:merge`, `s:todo`) |
| `Alt+H` / `Alt+T` | Multi-session manager (recent/templates/search) · Switch EN / RU |
| `Ctrl+S` / `Ctrl+Z` / `Ctrl+U` | Save atomically · Undo · Redo |

## Related Projects

- [FTXUI-kitty](https://github.com/OlegShishlyannikov/FTXUI-kitty) — FTXUI fork adding Kitty Graphics Protocol and an embedded `libvterm` terminal component.
- [ftxui-org](https://github.com/OlegShishlyannikov/ftxui-org) — Standalone Tree-sitter Emacs Org-mode view, LaTeX math, and Kitty media library powering `orgness`.

## License

Licensed under the [MIT License](LICENSE).
