#include "util/babel.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "org/document.hpp"
#include "org/escape.hpp"
#include "org/parser.hpp"
#include "util/atomic_fs.hpp"
#include "util/file_kind.hpp"
#include "util/subprocess.hpp"
#include "util/text.hpp"

namespace orgness::util {

namespace {

constexpr size_t kMaxStdoutBytes = 16 * 1024 * 1024;
constexpr size_t kMaxStderrBytes = 1 * 1024 * 1024;

std::string TrimTrailingNewlines(std::string_view s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return std::string(s);
}

std::vector<std::string> TokenizeArgs(std::string_view input) {
  std::vector<std::string> out;
  std::string cur;
  bool in_tok = false;
  char quote = '\0';
  for (size_t i = 0; i < input.size(); ++i) {
    const char c = input[i];
    if (quote != '\0') {
      if (c == quote) {
        quote = '\0';
      } else if (c == '\\' && quote == '"' && i + 1 < input.size() &&
                 (input[i + 1] == '"' || input[i + 1] == '\\')) {
        cur.push_back(input[++i]);
      } else {
        cur.push_back(c);
      }
      continue;
    }
    if (c == '\'' || c == '"') {
      quote = c;
      in_tok = true;
    } else if (std::isspace(static_cast<unsigned char>(c))) {
      if (in_tok) {
        out.push_back(std::move(cur));
        cur.clear();
        in_tok = false;
      }
    } else {
      cur.push_back(c);
      in_tok = true;
    }
  }
  if (in_tok) {
    out.push_back(std::move(cur));
  }
  return out;
}

std::filesystem::path ExpandAndResolve(std::string_view raw_path,
                                       const std::filesystem::path& base_dir) {
  std::string raw(raw_path);
  if (raw == "~" || raw.starts_with("~/")) {
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
      raw = std::string(home) + raw.substr(1);
    }
  }
  std::filesystem::path p(raw);
  if (p.is_relative() && !base_dir.empty()) {
    p = base_dir / p;
  }
  return p.lexically_normal();
}

struct ScopedTempDir {
  std::filesystem::path path;
  ScopedTempDir() = default;
  ~ScopedTempDir() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  }
  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;

  bool Create(std::string& err_out) {
    std::error_code ec;
    const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
    if (ec) {
      err_out = "temp dir error";
      return false;
    }
    std::string tmpl = (base / "orgness-babel-XXXXXX").string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (!::mkdtemp(buf.data())) {
      err_out = std::string("mkdtemp failed: ") + std::strerror(errno);
      return false;
    }
    path = buf.data();
    return true;
  }
};

bool WriteScriptFile(const std::filesystem::path& path,
                     std::string_view content,
                     std::string& err_out) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    err_out = "cannot write temp script";
    return false;
  }
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  if (!content.empty() && content.back() != '\n') {
    out.put('\n');
  }
  if (!out.good()) {
    err_out = "cannot flush temp script";
    return false;
  }
  return true;
}

struct ProcResult {
  int exit_code = -1;
  int exec_errno = 0;
  bool cancelled = false;
  bool timed_out = false;
  bool stdout_truncated = false;
  bool stderr_truncated = false;
  std::string out;
  std::string err;
};

ProcResult RunProcessGroup(const std::vector<std::string>& argv,
                           const std::filesystem::path& cwd,
                           const std::filesystem::path& stdin_file,
                           const std::filesystem::path& babel_file_env,
                           std::chrono::steady_clock::time_point deadline,
                           const std::atomic<bool>& cancel_flag) {
  ProcResult res;
  SubprocessSpec spec;
  spec.argv = argv;
  spec.cwd = cwd;
  spec.max_stdout_bytes = kMaxStdoutBytes;
  spec.max_stderr_bytes = kMaxStderrBytes;
  spec.kill_on_output_limit = true;
  spec.is_cancelled = [&cancel_flag]() {
    return cancel_flag.load(std::memory_order_relaxed);
  };
  const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - std::chrono::steady_clock::now())
                          .count();
  spec.timeout_ms = static_cast<int>(std::max<long long>(1, rem_ms));
  if (!stdin_file.empty()) {
    auto data = ReadFileAll(stdin_file);
    if (!data) {
      res.err = data.error().message;
      res.exec_errno = EIO;
      return res;
    }
    spec.stdin_data = std::move(*data);
  }
  if (!babel_file_env.empty()) {
    spec.env_overrides.emplace_back("ORGNESS_BABEL_FILE",
                                    babel_file_env.string());
  }
  int exec_errno = 0;
  auto run = RunSubprocess(spec, &exec_errno);
  if (!run) {
    res.err = run.error();
    res.exec_errno = exec_errno != 0 ? exec_errno : EIO;
    return res;
  }
  res.exit_code = run->exit_code;
  res.out = std::move(run->stdout_data);
  res.err = std::move(run->stderr_data);
  res.stdout_truncated = run->stdout_truncated;
  res.stderr_truncated = run->stderr_truncated;
  res.timed_out = run->timed_out;
  res.cancelled = run->cancelled;
  return res;
}

std::string FormatExampleBlock(std::string_view content) {
  const std::string escaped = EscapeOrgExampleBody(content);
  std::string out = "#+RESULTS:\n#+begin_example\n";
  if (!escaped.empty()) {
    out += escaped;
    out.push_back('\n');
  }
  out += "#+end_example";
  return out;
}

std::string FormatDiagnosticText(const ProcResult& proc,
                                 std::string_view trailer) {
  std::string body;
  const bool binary_out = proc.out.find('\0') != std::string::npos;
  const std::string out_trim = binary_out ? std::string{} : TrimTrailingNewlines(proc.out);
  const std::string err_trim = TrimTrailingNewlines(proc.err);
  if (!out_trim.empty()) {
    body += out_trim;
    if (!err_trim.empty()) {
      body += "\n[stderr]\n";
      body += err_trim;
    }
  } else if (!err_trim.empty()) {
    body += err_trim;
  }
  if (!trailer.empty()) {
    if (!body.empty()) {
      body.push_back('\n');
    }
    body.append(trailer);
  }
  return body;
}

struct FileStamp {
  bool exists = false;
  std::filesystem::file_time_type mtime{};
  uintmax_t size = 0;
};

FileStamp ReadFileStamp(const std::filesystem::path& p) {
  FileStamp s;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(p, ec) || ec) {
    return s;
  }
  s.exists = true;
  s.mtime = std::filesystem::last_write_time(p, ec);
  s.size = std::filesystem::file_size(p, ec);
  return s;
}

bool FileWasUpdated(const FileStamp& before, const FileStamp& after) {
  if (!after.exists) return false;
  if (!before.exists) return true;
  return before.mtime != after.mtime || before.size != after.size;
}

std::string DotFormatForPath(const std::filesystem::path& p) {
  std::string ext = ToLowerAscii(p.extension().string());
  if (!ext.empty() && ext.front() == '.') {
    ext.erase(0, 1);
  }
  if (ext.empty()) {
    return "png";
  }
  if (ext == "jpeg") {
    return "jpg";
  }
  return ext;
}

std::string FormatFileResultLink(const std::filesystem::path& abs_file,
                                 const std::filesystem::path& org_dir,
                                 std::string_view raw_fallback) {
  if (!org_dir.empty()) {
    std::error_code ec;
    const std::filesystem::path base = std::filesystem::weakly_canonical(org_dir, ec);
    const std::filesystem::path target = std::filesystem::weakly_canonical(abs_file, ec);
    const std::filesystem::path rel = target.lexically_relative(base);
    if (!rel.empty() && rel.native().find("..") != 0) {
      return "#+RESULTS:\n[[file:" + rel.generic_string() + "]]";
    }
  }
  return "#+RESULTS:\n[[file:" + std::string(raw_fallback) + "]]";
}

bool TryParseBlockBeginKind(std::string_view trimmed_line,
                            std::string& out_kind_lower) {
  if (!StartsWithIgnoreCaseAscii(trimmed_line, "#+begin_")) {
    return false;
  }
  const std::string_view rest = trimmed_line.substr(8);
  size_t end = 0;
  while (end < rest.size() && rest[end] != ' ' && rest[end] != '\t' &&
         rest[end] != '\r') {
    ++end;
  }
  if (end == 0) {
    return false;
  }
  out_kind_lower = ToLowerAscii(rest.substr(0, end));
  return true;
}

bool IsBlockEndKind(std::string_view trimmed_line, std::string_view kind_lower) {
  if (!StartsWithIgnoreCaseAscii(trimmed_line, "#+end_")) {
    return false;
  }
  return EqualsIgnoreCaseAscii(TrimAllWs(trimmed_line.substr(6)), kind_lower);
}

bool IsDrawerStartLine(std::string_view trimmed_line) {
  const std::string_view t = TrimAllWs(trimmed_line);
  if (t.size() < 3 || t.front() != ':' || t.back() != ':') {
    return false;
  }
  const std::string_view inner = t.substr(1, t.size() - 2);
  if (EqualsIgnoreCaseAscii(inner, "END")) {
    return false;
  }
  for (char c : inner) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (!std::isalnum(uc) && c != '_' && c != '-') {
      return false;
    }
  }
  return true;
}

bool IsCol0Heading(std::string_view line) {
  size_t stars = 0;
  while (stars < line.size() && line[stars] == '*') {
    ++stars;
  }
  return stars > 0 && stars < line.size() && line[stars] == ' ';
}

}  // namespace

bool IsBabelLanguageSupported(std::string_view language) {
  const std::string l = ToLowerAscii(language);
  return l == "sh" || l == "shell" || l == "bash" || l == "zsh" ||
         l == "python" || l == "python3" || l == "py" || l == "js" ||
         l == "javascript" || l == "node" || l == "ts" || l == "typescript" ||
         l == "lua" || l == "ruby" || l == "rb" || l == "perl" || l == "pl" ||
         l == "jq" || l == "dot" || l == "graphviz" || l == "sql" ||
         l == "sqlite" || l == "sqlite3" || l == "c" || l == "cpp" ||
         l == "c++" || l == "cxx" || l == "rust" || l == "rs" || l == "go" ||
         l == "golang";
}

BabelHeaderArgs ParseBabelHeaderArgs(std::string_view raw_args) {
  BabelHeaderArgs args;
  const auto tokens = TokenizeArgs(raw_args);
  for (size_t i = 0; i < tokens.size();) {
    const std::string key = ToLowerAscii(tokens[i]);
    if (key.empty() || key.front() != ':') {
      ++i;
      continue;
    }
    ++i;
    if (key == ":results") {
      while (i < tokens.size() &&
             (tokens[i].empty() || tokens[i].front() != ':')) {
        const std::string val = ToLowerAscii(tokens[i++]);
        if (val == "silent") {
          args.mode = BabelResultsMode::Silent;
        } else if (val == "raw") {
          args.mode = BabelResultsMode::Raw;
        } else if (val == "file") {
          args.mode = BabelResultsMode::File;
        } else if (val == "replace" || val == "output" || val == "verbatim") {
          if (args.mode != BabelResultsMode::Raw &&
              args.mode != BabelResultsMode::File &&
              args.mode != BabelResultsMode::Silent) {
            args.mode = BabelResultsMode::Replace;
          }
        }
      }
      continue;
    }
    if (i >= tokens.size() || (!tokens[i].empty() && tokens[i].front() == ':')) {
      continue;
    }
    const std::string& val = tokens[i++];
    if (key == ":file") {
      args.file = val;
    } else if (key == ":dir") {
      args.dir = val;
    } else if (key == ":db") {
      args.db = val;
    } else if (key == ":timeout") {
      int sec = 0;
      const auto [ptr, ec] =
          std::from_chars(val.data(), val.data() + val.size(), sec);
      if (ec == std::errc{} && ptr == val.data() + val.size() && sec > 0) {
        args.timeout_sec = std::clamp(sec, 1, 600);
      }
    }
  }
  return args;
}

std::string EscapeOrgExampleBody(std::string_view text) {
  const std::string trimmed = TrimTrailingNewlines(text);
  if (trimmed.empty()) {
    return {};
  }
  return org::EscapeOrgExampleBody(trimmed);
}

BabelOutcome RunBabelBlock(const BabelRequest& req,
                           const std::atomic<bool>& cancel_flag) {
  BabelOutcome out;
  const std::string lang = ToLowerAscii(req.language);
  if (!IsBabelLanguageSupported(lang)) {
    out.supported = false;
    out.notice = "unsupported lang: " + req.language;
    return out;
  }
  const BabelHeaderArgs hdr = ParseBabelHeaderArgs(req.header_args);
  std::error_code cwd_ec;
  const std::filesystem::path proc_cwd = std::filesystem::current_path(cwd_ec);
  const std::filesystem::path org_dir =
      req.session_path.empty() ? proc_cwd
                               : (req.session_path.parent_path().empty()
                                      ? proc_cwd
                                      : req.session_path.parent_path());
  const std::filesystem::path base_dir =
      req.working_dir.empty() ? org_dir : req.working_dir;
  const std::filesystem::path effective_dir =
      hdr.dir.empty() ? base_dir : ExpandAndResolve(hdr.dir, base_dir);
  std::filesystem::path abs_file;
  FileStamp before_stamp;
  if (!hdr.file.empty()) {
    abs_file = ExpandAndResolve(hdr.file, effective_dir);
    std::error_code mk_ec;
    if (!abs_file.parent_path().empty()) {
      std::filesystem::create_directories(abs_file.parent_path(), mk_ec);
    }
    before_stamp = ReadFileStamp(abs_file);
  }

  ScopedTempDir tmp;
  std::string tmp_err;
  if (!tmp.Create(tmp_err)) {
    out.notice = std::move(tmp_err);
    return out;
  }

  std::string ext = "txt";
  if (lang == "sh" || lang == "shell") ext = "sh";
  else if (lang == "bash") ext = "bash";
  else if (lang == "zsh") ext = "zsh";
  else if (lang == "python" || lang == "python3" || lang == "py") ext = "py";
  else if (lang == "js" || lang == "javascript" || lang == "node") ext = "js";
  else if (lang == "ts" || lang == "typescript") ext = "ts";
  else if (lang == "lua") ext = "lua";
  else if (lang == "ruby" || lang == "rb") ext = "rb";
  else if (lang == "perl" || lang == "pl") ext = "pl";
  else if (lang == "jq") ext = "jq";
  else if (lang == "dot" || lang == "graphviz") ext = "dot";
  else if (lang == "sql" || lang == "sqlite" || lang == "sqlite3") ext = "sql";
  else if (lang == "c") ext = "c";
  else if (lang == "cpp" || lang == "c++" || lang == "cxx") ext = "cpp";
  else if (lang == "rust" || lang == "rs") ext = "rs";
  else if (lang == "go" || lang == "golang") ext = "go";

  const std::filesystem::path script_path = tmp.path / ("main." + ext);
  if (!WriteScriptFile(script_path, req.code, tmp_err)) {
    out.notice = std::move(tmp_err);
    return out;
  }

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(hdr.timeout_sec);
  std::vector<std::string> compile_cmd;
  std::vector<std::string> run_cmd;
  std::vector<std::string> fallback_run_cmd;
  std::filesystem::path stdin_file;
  const std::filesystem::path bin_path = tmp.path / "run";

  if (lang == "sh" || lang == "shell") run_cmd = {"sh", script_path.string()};
  else if (lang == "bash") run_cmd = {"bash", script_path.string()};
  else if (lang == "zsh") run_cmd = {"zsh", script_path.string()};
  else if (lang == "python" || lang == "python3" || lang == "py") {
    run_cmd = {"python3", script_path.string()};
  } else if (lang == "js" || lang == "javascript" || lang == "node") {
    run_cmd = {"node", script_path.string()};
  } else if (lang == "ts" || lang == "typescript") {
    run_cmd = {"bun", "run", script_path.string()};
    fallback_run_cmd = {"deno", "run", "--allow-all", script_path.string()};
  } else if (lang == "lua") run_cmd = {"lua", script_path.string()};
  else if (lang == "ruby" || lang == "rb") run_cmd = {"ruby", script_path.string()};
  else if (lang == "perl" || lang == "pl") run_cmd = {"perl", script_path.string()};
  else if (lang == "jq") run_cmd = {"jq", "-n", "-f", script_path.string()};
  else if (lang == "dot" || lang == "graphviz") {
    const std::string fmt = abs_file.empty() ? "png" : DotFormatForPath(abs_file);
    run_cmd = {"dot", "-T" + fmt};
    if (!abs_file.empty()) {
      run_cmd.emplace_back("-o");
      run_cmd.push_back(abs_file.string());
    }
    run_cmd.push_back(script_path.string());
  } else if (lang == "sql" || lang == "sqlite" || lang == "sqlite3") {
    const std::string db =
        (hdr.db.empty() || hdr.db == ":memory:")
            ? ":memory:"
            : ExpandAndResolve(hdr.db, effective_dir).string();
    run_cmd = {"sqlite3", "-header", "-column", db};
    stdin_file = script_path;
  } else if (lang == "c") {
    compile_cmd = {"gcc", "-std=c17", "-O0", script_path.string(), "-lm", "-o",
                   bin_path.string()};
    run_cmd = {bin_path.string()};
  } else if (lang == "cpp" || lang == "c++" || lang == "cxx") {
    compile_cmd = {"g++", "-std=c++20", "-O0", script_path.string(), "-o",
                   bin_path.string()};
    run_cmd = {bin_path.string()};
  } else if (lang == "rust" || lang == "rs") {
    compile_cmd = {"rustc", "--edition=2021", script_path.string(), "-o",
                   bin_path.string()};
    run_cmd = {bin_path.string()};
  } else if (lang == "go" || lang == "golang") {
    compile_cmd = {"go", "build", "-o", bin_path.string(), script_path.string()};
    run_cmd = {bin_path.string()};
  }

  ProcResult proc;
  const std::string* invoked_bin = nullptr;
  if (!compile_cmd.empty()) {
    invoked_bin = &compile_cmd[0];
    proc = RunProcessGroup(compile_cmd, effective_dir, {}, abs_file, deadline,
                           cancel_flag);
    if (proc.cancelled) {
      out.cancelled = true;
      out.notice = "cancelled";
      return out;
    }
    if (proc.timed_out) {
      out.timed_out = true;
      out.exit_code = proc.exit_code;
      out.notice = "timeout";
      if (hdr.mode != BabelResultsMode::Silent) {
        out.modify_document = true;
        out.formatted_result = FormatExampleBlock(FormatDiagnosticText(
            proc, "[timeout after " + std::to_string(hdr.timeout_sec) + "s]"));
      }
      return out;
    }
    if (proc.exec_errno != 0) {
      out.notice = *invoked_bin + ": " + std::strerror(proc.exec_errno);
      return out;
    }
    if (proc.exit_code != 0) {
      out.exit_code = proc.exit_code;
      out.notice = "compile error (" + std::to_string(proc.exit_code) + ")";
      if (hdr.mode != BabelResultsMode::Silent) {
        out.modify_document = true;
        out.formatted_result = FormatExampleBlock(FormatDiagnosticText(
            proc, "[exit " + std::to_string(proc.exit_code) + "]"));
      }
      return out;
    }
  }

  invoked_bin = &run_cmd[0];
  proc = RunProcessGroup(run_cmd, effective_dir, stdin_file, abs_file, deadline,
                         cancel_flag);
  if (proc.exec_errno == ENOENT && !fallback_run_cmd.empty()) {
    invoked_bin = &fallback_run_cmd[0];
    proc = RunProcessGroup(fallback_run_cmd, effective_dir, stdin_file,
                           abs_file, deadline, cancel_flag);
  }
  if (proc.cancelled) {
    out.cancelled = true;
    out.notice = "cancelled";
    return out;
  }
  if (proc.exec_errno != 0) {
    out.notice = !proc.err.empty()
                     ? proc.err
                     : (*invoked_bin + ": " + std::strerror(proc.exec_errno));
    return out;
  }
  if (proc.stdout_truncated) {
    out.notice = "output truncated (>16 MB)";
    return out;
  }
  if (proc.stderr_truncated) {
    out.notice = "stderr truncated (>1 MB)";
    return out;
  }
  if (proc.timed_out) {
    out.timed_out = true;
    out.exit_code = proc.exit_code;
    out.notice = "timeout";
    if (hdr.mode != BabelResultsMode::Silent) {
      out.modify_document = true;
      out.formatted_result = FormatExampleBlock(FormatDiagnosticText(
          proc, "[timeout after " + std::to_string(hdr.timeout_sec) + "s]"));
    }
    return out;
  }

  out.exit_code = proc.exit_code;
  if (proc.exit_code != 0) {
    out.notice = "exit " + std::to_string(proc.exit_code);
    if (hdr.mode != BabelResultsMode::Silent) {
      out.modify_document = true;
      out.formatted_result = FormatExampleBlock(FormatDiagnosticText(
          proc, "[exit " + std::to_string(proc.exit_code) + "]"));
    }
    return out;
  }

  if (hdr.mode == BabelResultsMode::Silent) {
    out.notice = "ok";
    return out;
  }

  if (!abs_file.empty()) {
    const FileStamp after_stamp = ReadFileStamp(abs_file);
    if (!FileWasUpdated(before_stamp, after_stamp) && !proc.out.empty()) {
      const auto saved = org::WriteFileAtomicSimple(abs_file, proc.out);
      if (saved.status != org::SaveStatus::Ok) {
        out.notice = saved.error;
        return out;
      }
    }
    if (!ReadFileStamp(abs_file).exists) {
      out.notice = "no output file";
      return out;
    }
    out.modify_document = true;
    out.formatted_result = FormatFileResultLink(abs_file, org_dir, hdr.file);
    if (!TrimAllWs(proc.err).empty()) {
      out.notice = "ok (stderr)";
    }
    return out;
  }

  if (hdr.mode == BabelResultsMode::File) {
    const std::string_view rel = TrimAllWs(proc.out);
    if (rel.empty()) {
      out.modify_document = true;
      out.formatted_result.clear();
      out.notice = "ok (no output)";
      return out;
    }
    out.modify_document = true;
    out.formatted_result = "#+RESULTS:\n[[file:" + std::string(rel) + "]]";
    return out;
  }

  if (!proc.out.empty()) {
    const std::string mime = DetectMimeFromBytes(proc.out);
    const FileKind kind = ClassifyMimeType(mime);
    if (kind == FileKind::Image || kind == FileKind::Video) {
      const std::string_view media_ext = MediaExtensionForMime(mime);
      if (!media_ext.empty()) {
        const auto stored = org::WriteBytesToArtifacts(req.session_path, "babel",
                                                       media_ext, proc.out);
        if (!stored.error.empty()) {
          out.notice = stored.error;
          return out;
        }
        out.modify_document = true;
        out.formatted_result = "#+RESULTS:\n[[" + stored.relative_link + "]]";
        if (!TrimAllWs(proc.err).empty()) {
          out.notice = "ok (stderr)";
        }
        return out;
      }
    }
    if (proc.out.find('\0') != std::string::npos) {
      out.notice = "binary output (" + (mime.empty() ? "unknown" : mime) +
                   ", " + std::to_string(proc.out.size()) + " B)";
      return out;
    }
  }

  const std::string out_trim = TrimTrailingNewlines(proc.out);
  const std::string err_trim = TrimTrailingNewlines(proc.err);
  if (out_trim.empty() && err_trim.empty()) {
    out.modify_document = true;
    out.formatted_result.clear();
    out.notice = "ok (no output)";
    return out;
  }
  out.modify_document = true;
  if (hdr.mode == BabelResultsMode::Raw) {
    out.formatted_result = "#+RESULTS:\n" +
                           (out_trim.empty() ? err_trim : out_trim);
  } else {
    out.formatted_result = FormatExampleBlock(FormatDiagnosticText(proc, {}));
  }
  return out;
}

std::optional<std::string> UpsertBabelResultInBody(
    std::string_view raw_body,
    size_t expected_block_index,
    std::string_view expected_unescaped_code,
    std::string_view formatted_result) {
  if (raw_body.empty()) {
    return std::nullopt;
  }
  const auto lines = SplitLinesView(raw_body);
  struct SrcBlockInfo {
    size_t start_line = 0;
    size_t end_line = 0;
    std::string indent;
    std::string code;
  };
  std::vector<SrcBlockInfo> blocks;
  for (size_t i = 0; i < lines.size(); ++i) {
    const std::string_view trimmed = TrimLeftWs(lines[i]);
    std::string kind;
    if (!TryParseBlockBeginKind(trimmed, kind)) {
      continue;
    }
    size_t j = i + 1;
    std::string code;
    while (j < lines.size() && !IsBlockEndKind(TrimLeftWs(lines[j]), kind)) {
      if (kind == "src") {
        if (j > i + 1) {
          code.push_back('\n');
        }
        code += org::UnescapeOrgLine(lines[j], /*block_mode=*/true);
      }
      ++j;
    }
    if (j >= lines.size()) {
      break;
    }
    if (kind == "src") {
      const size_t indent_len = lines[j].size() - TrimLeftWs(lines[j]).size();
      blocks.push_back(
          {i, j, std::string(lines[j].substr(0, indent_len)), std::move(code)});
    }
    i = j;
  }

  const SrcBlockInfo* target = nullptr;
  if (expected_block_index < blocks.size() &&
      blocks[expected_block_index].code == expected_unescaped_code) {
    target = &blocks[expected_block_index];
  } else {
    for (const auto& b : blocks) {
      if (b.code == expected_unescaped_code) {
        target = &b;
        break;
      }
    }
  }
  if (!target) {
    return std::nullopt;
  }

  size_t r = target->end_line + 1;
  while (r < lines.size() && TrimAllWs(lines[r]).empty()) {
    ++r;
  }
  size_t replace_start = target->end_line + 1;
  size_t replace_end = target->end_line + 1;
  bool had_existing = false;
  if (r < lines.size() &&
      StartsWithIgnoreCaseAscii(TrimLeftWs(lines[r]), "#+results:")) {
    had_existing = true;
    ++r;
    while (r < lines.size() &&
           StartsWithIgnoreCaseAscii(TrimLeftWs(lines[r]), "#+attr_")) {
      ++r;
    }
    if (r < lines.size() && !TrimAllWs(lines[r]).empty()) {
      const std::string_view first = TrimLeftWs(lines[r]);
      std::string kind;
      if (TryParseBlockBeginKind(first, kind)) {
        ++r;
        while (r < lines.size() && !IsBlockEndKind(TrimLeftWs(lines[r]), kind)) {
          ++r;
        }
        if (r < lines.size()) {
          ++r;
        }
      } else if (IsDrawerStartLine(first)) {
        ++r;
        while (r < lines.size() &&
               !EqualsIgnoreCaseAscii(TrimAllWs(lines[r]), ":END:")) {
          ++r;
        }
        if (r < lines.size()) {
          ++r;
        }
      } else if (first == ":" || first.starts_with(": ")) {
        while (r < lines.size()) {
          const std::string_view t = TrimLeftWs(lines[r]);
          if (t != ":" && !t.starts_with(": ")) {
            break;
          }
          ++r;
        }
      } else if (first.starts_with("|")) {
        while (r < lines.size() && TrimLeftWs(lines[r]).starts_with("|")) {
          ++r;
        }
      } else {
        while (r < lines.size()) {
          const std::string_view cur = lines[r];
          const std::string_view t = TrimLeftWs(cur);
          if (TrimAllWs(cur).empty() || IsCol0Heading(cur) ||
              t.starts_with("#+") || IsDrawerStartLine(t)) {
            break;
          }
          ++r;
        }
      }
    }
    replace_end = r;
  }

  if (formatted_result.empty() && !had_existing) {
    return std::string(raw_body);
  }

  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + 8);
  for (size_t i = 0; i < replace_start; ++i) {
    out_lines.emplace_back(lines[i]);
  }
  if (!formatted_result.empty()) {
    out_lines.emplace_back();
    for (const std::string_view rl : SplitLinesView(formatted_result)) {
      if (!target->indent.empty() && !rl.empty()) {
        out_lines.push_back(target->indent + std::string(rl));
      } else {
        out_lines.emplace_back(rl);
      }
    }
    if (replace_end < lines.size() && !TrimAllWs(lines[replace_end]).empty()) {
      out_lines.emplace_back();
    }
  }
  size_t tail_start = replace_end;
  if (formatted_result.empty()) {
    while (tail_start < lines.size() && TrimAllWs(lines[tail_start]).empty()) {
      ++tail_start;
    }
    if (tail_start < lines.size()) {
      out_lines.emplace_back();
    }
  }
  for (size_t i = tail_start; i < lines.size(); ++i) {
    out_lines.emplace_back(lines[i]);
  }

  std::string joined;
  for (size_t i = 0; i < out_lines.size(); ++i) {
    if (i > 0) {
      joined.push_back('\n');
    }
    joined += out_lines[i];
  }
  return joined;
}

}  // namespace orgness::util
