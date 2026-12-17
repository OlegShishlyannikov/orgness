#include "ui/platform_io.hpp"

#include "util/codec.hpp"
#include "util/subprocess.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <format>
#include <functional>
#include <iostream>
#include <system_error>
#include <sys/wait.h>
#include <unistd.h>

#include "ftxui-kitty/screen/string.hpp"

namespace orgness::ui {

namespace {

constexpr int kClipboardReadTimeoutMs = 1500;
constexpr size_t kMaxClipboardPngBytes = 32u * 1024u * 1024u;
constexpr size_t kMaxClipboardTextBytes = 4u * 1024u * 1024u;
constexpr size_t kMaxOsc52Bytes = 64u * 1024u;

std::string ErrnoMessage(int err) {
  return std::error_code(err, std::generic_category()).message();
}

bool RunClipboardCapture(std::vector<std::string> argv,
                         std::string& out,
                         size_t max_bytes) {
  util::SubprocessSpec spec;
  spec.argv = std::move(argv);
  spec.timeout_ms = kClipboardReadTimeoutMs;
  spec.max_stdout_bytes = max_bytes;
  spec.merge_stderr_to_stdout = false;
  auto res = util::RunSubprocess(spec);
  if (!res || res->timed_out || res->cancelled || res->stdout_truncated ||
      res->exit_code != 0 || res->stdout_data.empty()) {
    return false;
  }
  out = std::move(res->stdout_data);
  return true;
}

bool HasExecutableInPath(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  if (name.find('/') != std::string_view::npos) {
    return ::access(std::string(name).c_str(), X_OK) == 0;
  }
  const char* path_env = std::getenv("PATH");
  if (!path_env || path_env[0] == '\0') {
    return false;
  }
  std::string_view remaining(path_env);
  while (!remaining.empty()) {
    const size_t colon = remaining.find(':');
    const std::string_view dir =
        (colon == std::string_view::npos) ? remaining
                                          : remaining.substr(0, colon);
    if (!dir.empty()) {
      std::string cand;
      cand.reserve(dir.size() + 1 + name.size());
      cand.append(dir);
      if (cand.back() != '/') {
        cand.push_back('/');
      }
      cand.append(name);
      if (::access(cand.c_str(), X_OK) == 0) {
        return true;
      }
    }
    if (colon == std::string_view::npos) {
      break;
    }
    remaining.remove_prefix(colon + 1);
  }
  return false;
}

bool RunClipboardFeed(std::vector<std::string> argv, std::string_view data) {
  if (argv.empty() || !HasExecutableInPath(argv.front())) {
    return false;
  }
  // Clipboard owners (xclip, wl-copy) stay resident to serve selection
  // requests and may inherit open pipes. Launching detached with /dev/null
  // stdio feeds stdin and returns immediately without stalling or killing the
  // clipboard daemon.
  util::SubprocessSpec spec;
  spec.argv = std::move(argv);
  spec.stdin_data = std::string(data);
  spec.detached_async = true;
  auto res = util::RunSubprocess(spec);
  return res.has_value() && res->exit_code == 0;
}

bool HasNonEmptyEnv(const char* name) {
  const char* val = std::getenv(name);
  return val != nullptr && val[0] != '\0';
}

bool IsWaylandSocketReachable() {
  const char* wd = std::getenv("WAYLAND_DISPLAY");
  if (!wd || wd[0] == '\0') {
    return false;
  }
  std::string sock;
  if (wd[0] == '/') {
    sock = wd;
  } else {
    const char* rt = std::getenv("XDG_RUNTIME_DIR");
    if (!rt || rt[0] == '\0') {
      return false;
    }
    sock = std::string(rt) + "/" + wd;
  }
  return ::access(sock.c_str(), R_OK | W_OK) == 0;
}

}  // namespace

FlowControlGuard::FlowControlGuard() {
  if (!::isatty(STDIN_FILENO)) {
    return;
  }
  if (::tcgetattr(STDIN_FILENO, &saved_) != 0) {
    return;
  }
  termios raw = saved_;
  raw.c_iflag &= ~static_cast<tcflag_t>(IXON | IXOFF);
  if (::tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
    active_ = true;
  }
}

FlowControlGuard::~FlowControlGuard() {
  if (active_) {
    ::tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
  }
}

std::string_view PromptPrefix(PromptMode mode) noexcept {
  switch (mode) {
    case PromptMode::Search:
      return "/ ";
    case PromptMode::Filter:
      return "filter ";
    case PromptMode::Merge:
      return "merge ";
    case PromptMode::Rename:
      return "rename ";
    case PromptMode::Attach:
      return "attach ";
    case PromptMode::Property:
      return "prop ";
    case PromptMode::None:
      return "";
  }
  return "";
}

std::string Base64Encode(std::string_view data) {
  return util::Base64Encode(data);
}

void CopyToClipboardOsc52(std::string_view text) {
  if (!::isatty(STDOUT_FILENO) || text.size() > kMaxOsc52Bytes) {
    return;
  }
  std::string seq = "\033]52;c;" + Base64Encode(text) + "\033\\";
  const char* tmux = std::getenv("TMUX");
  const char* term = std::getenv("TERM");
  const bool in_tmux =
      tmux != nullptr && tmux[0] != '\0' && term != nullptr &&
      (std::string_view(term).starts_with("tmux") ||
       std::string_view(term).starts_with("screen"));
  if (in_tmux) {
    std::string wrapped = "\033Ptmux;";
    for (char c : seq) {
      wrapped.push_back(c);
      if (c == '\033') {
        wrapped.push_back('\033');
      }
    }
    wrapped += "\033\\";
    seq = std::move(wrapped);
  }
  std::cout << seq << std::flush;
}

std::string ReadClipboardPng() {
  std::string bytes;
  if (HasNonEmptyEnv("WAYLAND_DISPLAY")) {
    if (RunClipboardCapture({"wl-paste", "--no-newline", "--type", "image/png"},
                            bytes, kMaxClipboardPngBytes)) {
      return bytes;
    }
  }
  if (HasNonEmptyEnv("DISPLAY")) {
    if (RunClipboardCapture(
            {"xclip", "-selection", "clipboard", "-t", "image/png", "-o"},
            bytes, kMaxClipboardPngBytes)) {
      return bytes;
    }
  }
  return {};
}

void WriteClipboardText(std::string_view text) {
  bool native_ok = false;
  if (IsWaylandSocketReachable()) {
    native_ok = RunClipboardFeed({"wl-copy"}, text);
  }
  if (!native_ok && HasNonEmptyEnv("DISPLAY")) {
    native_ok =
        RunClipboardFeed({"xclip", "-selection", "clipboard", "-i"}, text) ||
        RunClipboardFeed({"xsel", "--clipboard", "--input"}, text);
  }
  const bool over_ssh = HasNonEmptyEnv("SSH_CONNECTION") ||
                        HasNonEmptyEnv("SSH_TTY") ||
                        HasNonEmptyEnv("SSH_CLIENT");
  if (!native_ok || over_ssh) {
    CopyToClipboardOsc52(text);
  }
}

std::string ReadClipboardText(const std::string& fallback) {
  std::string text;
  if (HasNonEmptyEnv("WAYLAND_DISPLAY")) {
    if (RunClipboardCapture({"wl-paste", "--no-newline"}, text,
                            kMaxClipboardTextBytes)) {
      return text;
    }
  }
  if (HasNonEmptyEnv("DISPLAY")) {
    if (RunClipboardCapture({"xclip", "-selection", "clipboard", "-o"}, text,
                            kMaxClipboardTextBytes)) {
      return text;
    }
    if (RunClipboardCapture({"xsel", "--clipboard", "--output"}, text,
                            kMaxClipboardTextBytes)) {
      return text;
    }
  }
  return fallback;
}

std::expected<void, std::string> LaunchExternalUrl(std::string_view url) {
  if (!url.starts_with("http://") && !url.starts_with("https://")) {
    return std::unexpected("unsupported url");
  }
  for (char c : url) {
    if (c == '\0' || c == '\r' || c == '\n') {
      return std::unexpected("invalid url");
    }
  }
  int errpipe[2];
  if (::pipe2(errpipe, O_CLOEXEC) != 0) {
    return std::unexpected("pipe failed: " + ErrnoMessage(errno));
  }

  const std::string url_str(url);
  const pid_t mid = ::fork();
  if (mid < 0) {
    const int err = errno;
    ::close(errpipe[0]);
    ::close(errpipe[1]);
    return std::unexpected("fork failed: " + ErrnoMessage(err));
  }
  if (mid == 0) {
    ::close(errpipe[0]);
    ::setsid();
    const pid_t grand = ::fork();
    if (grand < 0) {
      const int err = errno;
      const ssize_t ignored = ::write(errpipe[1], &err, sizeof(err));
      (void)ignored;
      ::_exit(127);
    }
    if (grand > 0) {
      ::_exit(0);
    }
    ::signal(SIGPIPE, SIG_DFL);
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) {
        ::close(devnull);
      }
    }
    const char* argv[] = {"xdg-open", url_str.c_str(), nullptr};
    ::execvp(argv[0], const_cast<char* const*>(argv));
    const int err = errno;
    const ssize_t ignored = ::write(errpipe[1], &err, sizeof(err));
    (void)ignored;
    ::_exit(127);
  }
  ::close(errpipe[1]);
  int status = 0;
  while (::waitpid(mid, &status, 0) < 0 && errno == EINTR) {
  }
  int child_err = 0;
  ssize_t n = 0;
  do {
    n = ::read(errpipe[0], &child_err, sizeof(child_err));
  } while (n < 0 && errno == EINTR);
  ::close(errpipe[0]);
  if (n == static_cast<ssize_t>(sizeof(child_err)) && child_err != 0) {
    return std::unexpected(
        (child_err == ENOENT)
            ? std::string("xdg-open not found")
            : ("xdg-open: " + ErrnoMessage(child_err)));
  }
  return {};
}

bool FoldedSearchIndex::MatchesSource(
    std::string_view haystack) const noexcept {
  return valid && source_size == haystack.size() &&
         source_hash == std::hash<std::string_view>{}(haystack);
}

FoldedSearchIndex BuildFoldedSearchIndex(std::string_view haystack) {
  FoldedSearchIndex idx;
  idx.folded = util::FoldCaseUtf8WithMap(haystack, idx.byte_map);
  idx.source_size = haystack.size();
  idx.source_hash = std::hash<std::string_view>{}(haystack);
  idx.valid = true;
  return idx;
}

std::vector<uint32_t> FindMatchesInIndex(const FoldedSearchIndex& index,
                                         std::string_view query) {
  if (!index.valid || query.empty()) {
    return {};
  }
  const std::string needle = util::FoldCaseUtf8(query);
  if (needle.empty()) {
    return {};
  }
  std::vector<uint32_t> hits;
  size_t pos = 0;
  while ((pos = index.folded.find(needle, pos)) != std::string::npos) {
    hits.push_back(index.byte_map[pos]);
    pos += needle.size();
  }
  return hits;
}

std::vector<uint32_t> FindMatches(std::string_view haystack,
                                  std::string_view query) {
  if (query.empty()) {
    return {};
  }
  const std::string needle = util::FoldCaseUtf8(query);
  if (needle.empty()) {
    return {};
  }
  std::vector<uint32_t> byte_map;
  const std::string folded = util::FoldCaseUtf8WithMap(haystack, byte_map);
  std::vector<uint32_t> hits;
  size_t pos = 0;
  while ((pos = folded.find(needle, pos)) != std::string::npos) {
    hits.push_back(byte_map[pos]);
    pos += needle.size();
  }
  return hits;
}

bool HasNonWhitespace(std::string_view sv) noexcept {
  return sv.find_first_not_of(" \t\r\n") != std::string_view::npos;
}

std::string SanitizeOrgLinkLabel(std::string_view raw,
                                 std::string_view untitled) {
  std::string out;
  out.reserve(raw.size());
  for (char c : raw) {
    if (c == '[') {
      out.push_back('(');
    } else if (c == ']') {
      out.push_back(')');
    } else if (c == '\r' || c == '\n') {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  const std::string_view trimmed = util::TrimWs(out);
  return trimmed.empty() ? std::string(untitled) : std::string(trimmed);
}

std::string FormatShortScheduleClock(const org::OrgTimestamp& ts,
                                     std::chrono::system_clock::time_point now) {
  const std::time_t now_tt = std::chrono::system_clock::to_time_t(now);
  std::tm lnow{};
  const bool have_now = (::localtime_r(&now_tt, &lnow) != nullptr);
  const bool same_day =
      have_now && (lnow.tm_year + 1900 == ts.year) &&
      (lnow.tm_mon + 1 == ts.month) && (lnow.tm_mday == ts.day);
  if (same_day) {
    return std::format("{:02d}:{:02d}", ts.hour, ts.minute);
  }
  if (ts.has_time) {
    return std::format("{:02d}-{:02d} {:02d}:{:02d}", ts.month, ts.day, ts.hour,
                       ts.minute);
  }
  return std::format("{:02d}-{:02d}", ts.month, ts.day);
}

std::string FormatRepeaterSuffix(const org::OrgRepeater& rep) {
  if (!rep.Valid()) {
    return {};
  }
  std::string out;
  switch (rep.kind) {
    case org::RepeaterKind::Cumulative:
      out.push_back('+');
      break;
    case org::RepeaterKind::CatchUp:
      out += "++";
      break;
    case org::RepeaterKind::Restart:
      out += ".+";
      break;
    case org::RepeaterKind::None:
      return {};
  }
  out += std::to_string(rep.amount);
  switch (rep.unit) {
    case org::RepeaterUnit::Minute:
      out.push_back('m');
      break;
    case org::RepeaterUnit::Hour:
      out.push_back('h');
      break;
    case org::RepeaterUnit::Day:
      out.push_back('d');
      break;
    case org::RepeaterUnit::Week:
      out.push_back('w');
      break;
    case org::RepeaterUnit::Month:
      out.push_back('M');
      break;
    case org::RepeaterUnit::Year:
      out.push_back('y');
      break;
  }
  return out;
}

std::string TruncateDisplayCols(std::string_view text,
                                int max_cols,
                                bool* was_truncated,
                                bool append_ellipsis) {
  if (max_cols <= 0) {
    if (was_truncated) {
      *was_truncated = !text.empty();
    }
    return {};
  }
  std::string out;
  int cols = 0;
  size_t i = 0;
  size_t last_space_bytes = 0;
  int last_space_cols = 0;
  bool truncated = false;
  const int budget =
      (append_ellipsis && max_cols > 1) ? (max_cols - 1) : max_cols;
  while (i < text.size()) {
    const unsigned char b0 = static_cast<unsigned char>(text[i]);
    size_t len = 1;
    if ((b0 & 0xE0) == 0xC0) len = 2;
    else if ((b0 & 0xF0) == 0xE0) len = 3;
    else if ((b0 & 0xF8) == 0xF0) len = 4;
    len = std::min(len, text.size() - i);
    const std::string_view cp = text.substr(i, len);
    const int w = std::max(0, ftxui::string_width(std::string(cp)));
    if (cols + w > max_cols) {
      truncated = true;
      break;
    }
    if ((cp == " " || cp == "\t") && cols <= budget && !out.empty()) {
      last_space_bytes = out.size();
      last_space_cols = cols;
    }
    out.append(cp);
    cols += w;
    i += len;
  }
  if (truncated && append_ellipsis && max_cols > 1) {
    if (last_space_bytes > 0 && last_space_cols >= budget / 2) {
      out.resize(last_space_bytes);
    } else {
      while (!out.empty() && ftxui::string_width(out) > budget) {
        size_t cut = out.size() - 1;
        while (cut > 0 &&
               (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) {
          --cut;
        }
        out.resize(cut);
      }
    }
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) {
    out.pop_back();
  }
  if (truncated && append_ellipsis && max_cols >= 1) {
    if (max_cols == 1) {
      out = "…";
    } else if (!out.empty()) {
      out += "…";
    } else {
      out = "…";
    }
  }
  if (was_truncated) {
    *was_truncated = truncated;
  }
  return out;
}

std::pair<std::string, std::string> SplitDraftTitleAndBody(
    std::string_view edited) {
  for (std::string_view line : util::SplitLinesView(edited)) {
    const std::string_view trimmed = util::TrimAllWs(line);
    if (!trimmed.empty()) {
      std::string title = TruncateDisplayCols(trimmed, 72);
      return {std::move(title), std::string(edited)};
    }
  }
  return {{}, {}};
}

std::string DeriveAssistantTitle(std::string_view body,
                                 org::NodeStatus status) {
  for (std::string_view line : util::SplitLinesView(body)) {
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t' ||
                             line.front() == '#' || line.front() == '*' ||
                             line.front() == '-')) {
      line.remove_prefix(1);
    }
    line = util::TrimRightWs(line);
    if (!line.empty()) {
      return TruncateDisplayCols(line, 64);
    }
  }
  if (status == org::NodeStatus::Cancelled) return "cancelled";
  if (status == org::NodeStatus::Error) return "error";
  return "reply";
}

std::string FormatKeyDebug(const ftxui::Event& event) {
  std::string out = event.DebugString();
  const std::string& bytes = event.input();
  out += " [";
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (i > 0) out.push_back(' ');
    out += std::format("{:02x}", static_cast<unsigned char>(bytes[i]));
  }
  out.push_back(']');
  return out;
}

bool IsDebuggableKeyEvent(const ftxui::Event& event) {
  if (event.is_mouse() || event.is_cursor_position() ||
      event.is_cursor_shape() || event.IsTerminalNameVersion() ||
      event.IsTerminalEmulator() || event.IsTerminalCapabilities() ||
      event == ftxui::Event::Custom) {
    return false;
  }
  const std::string& in = event.input();
  if (in.empty()) {
    return false;
  }
  // Ignore EmbeddedTerminal's internal PTY reader wake marker.
  if (in == std::string_view("\x01ftxui-kitty-term-wake\x01", 23)) {
    return false;
  }
  // Ignore raw DCS (ESC P) and OSC (ESC ]) terminal probe replies (e.g. DECRQSS).
  if (in.size() >= 2 && in[0] == '\x1b' && (in[1] == 'P' || in[1] == ']')) {
    return false;
  }
  return true;
}

bool IsAltReturn(const ftxui::Event& event) {
  const std::string& in = event.input();
  return in == "\x1b\r" || in == "\x1b\n";
}

bool IsSendPromptEvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  return in == "\x1b[13;5u" || in == "\x1b[27;5;13~" || in == "\x1b\r" ||
         in == "\x1b\n" || in == "\x1b[13;3u" || in == "\x1b[27;3;13~";
}

bool IsAltLetter(const ftxui::Event& event, char lower_letter) {
  const char lo = util::ToLowerAsciiChar(lower_letter);
  const char hi = util::ToUpperAsciiChar(lower_letter);
  const std::string& in = event.input();
  if (in.size() == 2 && in[0] == '\x1b') {
    if (in[1] == lo) {
      return true;
    }
    // Avoid bare ESC+O which introduces VT100 SS3 arrow/function sequences.
    if (lo != 'o' && in[1] == hi) {
      return true;
    }
  }
  const int lo_code = static_cast<unsigned char>(lo);
  const int hi_code = static_cast<unsigned char>(hi);
  return in == std::format("\x1b[{};3u", lo_code) ||
         in == std::format("\x1b[{};3u", hi_code) ||
         in == std::format("\x1b[27;3;{}~", lo_code) ||
         in == std::format("\x1b[27;3;{}~", hi_code);
}

bool IsCtrlLetter(const ftxui::Event& event, char lower_letter) {
  const char lo = util::ToLowerAsciiChar(lower_letter);
  if (lo < 'a' || lo > 'z') {
    return false;
  }
  const char ctrl_byte = static_cast<char>(lo - 'a' + 1);
  const std::string& in = event.input();
  if (in.size() == 1 && in[0] == ctrl_byte) {
    return true;
  }
  const int lo_code = static_cast<unsigned char>(lo);
  return in == std::format("\x1b[{};5u", lo_code) ||
         in == std::format("\x1b[27;5;{}~", lo_code);
}

}  // namespace orgness::ui
