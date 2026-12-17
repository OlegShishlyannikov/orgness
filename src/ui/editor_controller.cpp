#include "ui/editor_controller.hpp"

#include "ftxui-kitty/component/terminal.hpp"
#include "util/atomic_fs.hpp"
#include "util/file_kind.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <utility>

namespace orgness::ui {

struct EditorController::Impl {
  std::function<void()> on_wakeup;

  ftxui::Component editor_slot = ftxui::Container::Vertical({});
  ftxui::Component editor_terminal;
  std::atomic<bool> editor_exit_pending{false};

  bool editor_is_preamble = false;
  std::string editor_node_id;
  size_t editor_consumed_children = 0;
  std::filesystem::path editor_temp_path;
  std::string editor_initial_text;
  uint64_t editor_temp_seq = 0;

  mutable std::mutex babel_mu;
  std::jthread babel_thread;
  std::atomic<bool> babel_cancel{false};
  bool babel_running = false;
  bool babel_done = false;
  std::string babel_lang;
  std::string babel_node_id;
  size_t babel_block_index = 0;
  std::string babel_code;
  std::optional<util::BabelOutcome> babel_pending_outcome;

  explicit Impl(std::function<void()> wakeup) : on_wakeup(std::move(wakeup)) {}

  ~Impl() { Shutdown(); }

  void RemoveEditorTemp() {
    if (!editor_temp_path.empty()) {
      std::error_code ec;
      std::filesystem::remove(editor_temp_path, ec);
      editor_temp_path.clear();
    }
    editor_is_preamble = false;
    editor_node_id.clear();
    editor_consumed_children = 0;
    editor_initial_text.clear();
  }

  void OpenFileImpl(const std::filesystem::path& path, int line, int column) {
    editor_exit_pending.store(false, std::memory_order_relaxed);
    editor_slot->DetachAllChildren();
    editor_terminal.reset();

    ftxui::TerminalOptions term_opt;
    term_opt.command = util::BuildEditorCommand(path, line, column);
    Impl* self = this;
    term_opt.on_exit = [self]() {
      self->editor_exit_pending.store(true, std::memory_order_release);
      if (self->on_wakeup) {
        self->on_wakeup();
      }
    };
    editor_terminal = ftxui::EmbeddedTerminal(std::move(term_opt));
    editor_slot->Add(editor_terminal);
    editor_terminal->TakeFocus();
  }

  void Shutdown() {
    babel_cancel.store(true, std::memory_order_relaxed);
    if (babel_thread.joinable()) {
      babel_thread.request_stop();
      babel_thread.join();
    }
    editor_slot->DetachAllChildren();
    editor_terminal.reset();
    editor_exit_pending.store(false, std::memory_order_relaxed);
    RemoveEditorTemp();
  }
};

EditorController::EditorController(std::function<void()> on_wakeup)
    : impl_(std::make_unique<Impl>(std::move(on_wakeup))) {}

EditorController::~EditorController() = default;
EditorController::EditorController(EditorController&&) noexcept = default;
EditorController& EditorController::operator=(EditorController&&) noexcept =
    default;

ftxui::Component EditorController::EditorSlot() const {
  return impl_ ? impl_->editor_slot : nullptr;
}

void EditorController::OpenFile(const std::filesystem::path& path,
                                int line,
                                int column) {
  if (!impl_) {
    return;
  }
  impl_->RemoveEditorTemp();
  impl_->OpenFileImpl(path, line, column);
}

std::expected<void, std::string> EditorController::OpenTempNodeEditor(
    bool is_preamble,
    std::string node_id,
    size_t consumed_children,
    std::string initial_text) {
  if (!impl_) {
    return std::unexpected("editor controller uninitialized");
  }
  if (!initial_text.empty() && initial_text.back() != '\n') {
    initial_text.push_back('\n');
  }
  std::error_code ec;
  const std::filesystem::path tmp_dir =
      std::filesystem::temp_directory_path(ec);
  if (ec) {
    return std::unexpected("temp dir error");
  }
  std::filesystem::path tmp_path;
  int fd = -1;
  for (int attempt = 0; attempt < 32; ++attempt) {
    tmp_path = tmp_dir / ("orgness-node-" + std::to_string(::getpid()) + "-" +
                          std::to_string(++impl_->editor_temp_seq) + ".org");
    fd = ::open(tmp_path.c_str(),
                O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0 || errno != EEXIST) {
      break;
    }
  }
  if (fd < 0) {
    return std::unexpected("cannot create temp file");
  }
  size_t written = 0;
  while (written < initial_text.size()) {
    const ssize_t w = ::write(fd, initial_text.data() + written,
                              initial_text.size() - written);
    if (w < 0) {
      if (errno == EINTR) continue;
      break;
    }
    written += static_cast<size_t>(w);
  }
  const int close_rc = ::close(fd);
  if (written != initial_text.size() || close_rc != 0) {
    std::filesystem::remove(tmp_path, ec);
    return std::unexpected("cannot write temp file");
  }

  impl_->RemoveEditorTemp();
  impl_->editor_is_preamble = is_preamble;
  impl_->editor_node_id = std::move(node_id);
  impl_->editor_consumed_children = consumed_children;
  impl_->editor_temp_path = tmp_path;
  impl_->editor_initial_text = std::move(initial_text);
  impl_->OpenFileImpl(tmp_path, 0, 0);
  return {};
}

bool EditorController::IsEditorOpen() const noexcept {
  return impl_ && impl_->editor_terminal != nullptr;
}

bool EditorController::IsEditorExitPending() const noexcept {
  return impl_ && impl_->editor_exit_pending.load(std::memory_order_acquire);
}

ftxui::Component EditorController::ActiveTerminal() const {
  return impl_ ? impl_->editor_terminal : nullptr;
}

std::optional<EditorTempCommit> EditorController::ReapEditorIfDone() {
  if (!impl_ || !impl_->editor_exit_pending.exchange(
                    false, std::memory_order_acq_rel)) {
    return std::nullopt;
  }
  impl_->editor_slot->DetachAllChildren();
  impl_->editor_terminal.reset();

  if (impl_->editor_temp_path.empty()) {
    return std::nullopt;
  }
  const bool was_preamble = impl_->editor_is_preamble;
  std::string target_id = impl_->editor_node_id;
  const size_t consumed = impl_->editor_consumed_children;
  const std::string initial = impl_->editor_initial_text;

  auto read_res = util::ReadFileAll(impl_->editor_temp_path);
  impl_->RemoveEditorTemp();
  if (!read_res || *read_res == initial) {
    return std::nullopt;
  }
  return EditorTempCommit{
      .is_preamble = was_preamble,
      .node_id = std::move(target_id),
      .consumed_children = consumed,
      .updated_text = std::move(*read_res),
  };
}

ftxui::Element EditorController::RenderEditor(ftxui::Element background,
                                              int term_cols,
                                              int term_rows) const {
  using namespace ftxui;
  if (!impl_ || !impl_->editor_terminal) {
    return background;
  }
  const int modal_w = std::max(10, term_cols - 6);
  const int modal_h = std::max(5, term_rows - 4);
  Element pane = impl_->editor_terminal->Render() |
                 size(WIDTH, EQUAL, modal_w) | size(HEIGHT, EQUAL, modal_h);
  Element modal = vbox({
                      text(""),
                      hbox({text(" "), std::move(pane), text(" ")}),
                      text(""),
                  }) |
                  bgcolor(Color::RGB(18, 20, 26)) | clear_under | center;
  return dbox({std::move(background), std::move(modal)});
}

void EditorController::StartBabel(util::BabelRequest req,
                                  std::string node_id,
                                  size_t block_index,
                                  std::string code) {
  if (!impl_) {
    return;
  }
  if (impl_->babel_thread.joinable()) {
    impl_->babel_cancel.store(true, std::memory_order_relaxed);
    impl_->babel_thread.request_stop();
    impl_->babel_thread.join();
  }
  impl_->babel_cancel.store(false, std::memory_order_relaxed);
  {
    const std::lock_guard<std::mutex> lock(impl_->babel_mu);
    impl_->babel_running = true;
    impl_->babel_done = false;
    impl_->babel_lang = req.language;
    impl_->babel_node_id = std::move(node_id);
    impl_->babel_block_index = block_index;
    impl_->babel_code = std::move(code);
    impl_->babel_pending_outcome.reset();
  }
  Impl* self = impl_.get();
  impl_->babel_thread =
      std::jthread([self, req = std::move(req)](std::stop_token) {
        util::BabelOutcome res = util::RunBabelBlock(req, self->babel_cancel);
        {
          const std::lock_guard<std::mutex> lock(self->babel_mu);
          self->babel_pending_outcome = std::move(res);
          self->babel_done = true;
        }
        if (self->on_wakeup) {
          self->on_wakeup();
        }
      });
}

void EditorController::CancelBabel() {
  if (impl_) {
    impl_->babel_cancel.store(true, std::memory_order_relaxed);
  }
}

bool EditorController::IsBabelRunning() const noexcept {
  if (!impl_) {
    return false;
  }
  const std::lock_guard<std::mutex> lock(impl_->babel_mu);
  return impl_->babel_running;
}

std::string EditorController::BabelLanguage() const {
  if (!impl_) {
    return {};
  }
  const std::lock_guard<std::mutex> lock(impl_->babel_mu);
  return impl_->babel_lang;
}

std::optional<BabelCompleted> EditorController::ReapBabelIfDone(
    bool allow_deliver) {
  if (!impl_) {
    return std::nullopt;
  }
  bool finished = false;
  {
    const std::lock_guard<std::mutex> lock(impl_->babel_mu);
    finished = impl_->babel_done;
  }
  if (finished) {
    if (impl_->babel_thread.joinable()) {
      impl_->babel_thread.join();
    }
    const std::lock_guard<std::mutex> lock(impl_->babel_mu);
    impl_->babel_running = false;
    impl_->babel_done = false;
  }
  if (!allow_deliver) {
    return std::nullopt;
  }
  const std::lock_guard<std::mutex> lock(impl_->babel_mu);
  if (impl_->babel_running || !impl_->babel_pending_outcome.has_value()) {
    return std::nullopt;
  }
  BabelCompleted done{
      .node_id = std::move(impl_->babel_node_id),
      .block_index = impl_->babel_block_index,
      .code = std::move(impl_->babel_code),
      .outcome = std::move(*impl_->babel_pending_outcome),
  };
  impl_->babel_pending_outcome.reset();
  impl_->babel_node_id.clear();
  impl_->babel_code.clear();
  impl_->babel_lang.clear();
  return done;
}

void EditorController::Shutdown() {
  if (impl_) {
    impl_->Shutdown();
  }
}

}  // namespace orgness::ui
