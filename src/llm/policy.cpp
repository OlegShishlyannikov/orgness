#include "llm/policy.hpp"

#include "org/document.hpp"
#include "util/atomic_fs.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace orgness::llm {

namespace {

namespace fs = std::filesystem;

std::string ExpandTildeStr(std::string_view raw) {
  return util::ExpandTilde(raw).string();
}

// Glob matcher supporting '*' (any chars except '/'), '**' (any chars incl. '/'),
// and '?' (single char). For command strings (no_slash_split=true), '*' matches
// any character including '/'.
bool MatchGlobImpl(std::string_view pat,
                   std::string_view text,
                   bool star_matches_slash) {
  size_t pi = 0;
  size_t ti = 0;
  size_t star_p = std::string_view::npos;
  size_t star_t = 0;
  bool star_any = false;
  while (ti < text.size()) {
    if (pi + 1 < pat.size() && pat[pi] == '*' && pat[pi + 1] == '*') {
      star_p = pi + 2;
      star_t = ti;
      star_any = true;
      pi += 2;
      if (pi < pat.size() && pat[pi] == '/') {
        ++pi;
        star_p = pi;
      }
    } else if (pi < pat.size() && pat[pi] == '*') {
      star_p = ++pi;
      star_t = ti;
      star_any = star_matches_slash;
    } else if (pi < pat.size() &&
               (pat[pi] == '?' || pat[pi] == text[ti])) {
      ++pi;
      ++ti;
    } else if (star_p != std::string_view::npos &&
               (star_any || text[star_t] != '/')) {
      ++star_t;
      ti = star_t;
      pi = star_p;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == '*') {
    ++pi;
  }
  return pi == pat.size();
}

bool IsPathUnder(const fs::path& candidate, const fs::path& dir) {
  if (dir.empty()) {
    return false;
  }
  std::error_code ec1, ec2;
  const fs::path c = fs::weakly_canonical(candidate, ec1);
  const fs::path d = fs::weakly_canonical(dir, ec2);
  const std::string cs = (ec1 ? candidate.lexically_normal() : c).generic_string();
  const std::string ds = (ec2 ? dir.lexically_normal() : d).generic_string();
  if (cs == ds) {
    return true;
  }
  if (ds == "/") {
    return !cs.empty() && cs.front() == '/';
  }
  return cs.size() > ds.size() && cs.starts_with(ds) && cs[ds.size()] == '/';
}

fs::path ResolveCandidatePath(const fs::path& workspace_dir,
                              std::string_view raw_path) {
  const std::string expanded = ExpandTildeStr(util::TrimAllWs(raw_path));
  fs::path p(expanded);
  if (p.is_relative() && !workspace_dir.empty()) {
    p = workspace_dir / p;
  }
  std::error_code ec;
  const fs::path canon = fs::weakly_canonical(p, ec);
  return ec ? p.lexically_normal() : canon;
}

bool IsFilePathTool(std::string_view name) {
  return name == "read_file" || name == "write_file" || name == "edit_file" ||
         name == "list_dir" || name == "grep";
}

bool HasShellChaining(std::string_view cmd) {
  bool in_squote = false;
  bool in_dquote = false;
  for (size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    if (c == '\\' && !in_squote) {
      if (i + 1 < cmd.size()) {
        ++i;
      }
      continue;
    }
    if (c == '\'' && !in_dquote) {
      in_squote = !in_squote;
      continue;
    }
    if (c == '"' && !in_squote) {
      in_dquote = !in_dquote;
      continue;
    }
    if (!in_squote) {
      if (c == ';' || c == '|' || c == '&' || c == '`' || c == '\n' ||
          c == '>' || c == '<') {
        return true;
      }
      if (!in_dquote && (c == '(' || c == ')')) {
        return true;
      }
      if (c == '$' && i + 1 < cmd.size() && cmd[i + 1] == '(') {
        return true;
      }
    }
  }
  return false;
}

std::string ExtractTargetArg(std::string_view tool_name,
                             const nlohmann::json& args,
                             const fs::path& workspace_dir,
                             bool& is_path_arg) {
  is_path_arg = false;
  if (!args.is_object()) {
    return {};
  }
  if (tool_name == "run_command" || tool_name == "read_secret") {
    if (args.contains("command") && args["command"].is_string()) {
      return std::string(util::TrimAllWs(args["command"].get_ref<const std::string&>()));
    }
    return {};
  }
  if (IsFilePathTool(tool_name)) {
    is_path_arg = true;
    std::string raw;
    if (args.contains("path") && args["path"].is_string()) {
      raw = args["path"].get<std::string>();
    } else if (args.contains("dir") && args["dir"].is_string()) {
      raw = args["dir"].get<std::string>();
    }
    if (raw.empty()) {
      return workspace_dir.generic_string();
    }
    return ResolveCandidatePath(workspace_dir, raw).generic_string();
  }
  if (tool_name == "web_fetch" && args.contains("url") &&
      args["url"].is_string()) {
    return args["url"].get<std::string>();
  }
  return {};
}

bool IsSensitiveEnvFilename(std::string_view fname) {
  const std::string low = util::ToLowerAscii(fname);
  return low == ".env" ||
         (low.starts_with(".env.") && low != ".env.example" &&
          low != ".env.sample" && low != ".env.template");
}

bool IsSensitiveCommandPathToken(std::string_view raw,
                                   const fs::path& workspace_dir) {
  if (raw.empty()) {
    return false;
  }
  if (raw.find(".password-store") != std::string_view::npos ||
      raw.find("/.ssh") != std::string_view::npos ||
      raw == "~/.ssh" || raw.starts_with("~/.ssh/") ||
      raw == ".ssh" || raw.starts_with(".ssh/") ||
      raw.find("/.gnupg") != std::string_view::npos ||
      raw == "~/.gnupg" || raw.starts_with("~/.gnupg/") ||
      raw == ".gnupg" || raw.starts_with(".gnupg/")) {
    return true;
  }
  const fs::path p(raw);
  if (IsSensitiveEnvFilename(p.filename().string())) {
    return true;
  }
  if (raw.starts_with("~/") || raw.starts_with('/')) {
    if (PolicyEngine::IsHardDeniedPath(util::ExpandTilde(raw))) {
      return true;
    }
  } else if (!workspace_dir.empty() && !raw.starts_with('-')) {
    // Also catch relative symlinks inside workspace pointing to .env / ~/.ssh / etc.
    const fs::path cand = workspace_dir / p;
    std::error_code ec;
    const auto st = fs::symlink_status(cand, ec);
    if (!ec && (fs::is_symlink(st) || fs::exists(st))) {
      if (PolicyEngine::IsHardDeniedPath(cand)) {
        return true;
      }
    }
  }
  return false;
}

bool IsSensitiveCommandArg(std::string_view tok,
                           const fs::path& workspace_dir) {
  if (tok.empty()) {
    return false;
  }
  // Check glued redirections inside a token (e.g. "cat<.env" or "2>.env").
  const size_t redir_pos = tok.find_first_of("<>");
  if (redir_pos != std::string_view::npos) {
    size_t pos = redir_pos;
    while (pos < tok.size() && (tok[pos] == '<' || tok[pos] == '>')) {
      ++pos;
    }
    if (IsSensitiveCommandPathToken(tok.substr(pos), workspace_dir)) {
      return true;
    }
  }
  // Check flag/assignment values like "--file=.env" or "INPUT=~/.ssh/id_rsa".
  if (const size_t eq = tok.find('='); eq != std::string_view::npos) {
    if (IsSensitiveCommandPathToken(tok.substr(eq + 1), workspace_dir)) {
      return true;
    }
  }
  // Strip leading fd + redirection prefix like "<.env" or "2>.env".
  size_t pos = 0;
  while (pos < tok.size() && (tok[pos] >= '0' && tok[pos] <= '9')) {
    ++pos;
  }
  while (pos < tok.size() && (tok[pos] == '<' || tok[pos] == '>')) {
    ++pos;
  }
  return IsSensitiveCommandPathToken(tok.substr(pos), workspace_dir);
}

bool HasSensitiveCommandAccess(std::string_view cmd,
                               const fs::path& workspace_dir,
                               int depth = 0) {
  if (depth > 4) {
    return false;
  }
  if (cmd.find(".password-store") != std::string_view::npos) {
    return true;
  }
  // Split into command segments on shell operators and command substitutions
  // (including `$(...)` and backticks inside double quotes).
  std::vector<std::string_view> segments;
  bool in_squote = false;
  bool in_dquote = false;
  int subst_depth = 0;
  size_t seg_start = 0;
  for (size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    if (c == '\\' && !in_squote && i + 1 < cmd.size()) {
      ++i;
      continue;
    }
    if (c == '\'' && !in_dquote) {
      in_squote = !in_squote;
      continue;
    }
    if (c == '"' && !in_squote) {
      in_dquote = !in_dquote;
      continue;
    }
    if (!in_squote) {
      if (c == '`') {
        segments.push_back(cmd.substr(seg_start, i - seg_start));
        seg_start = i + 1;
        continue;
      }
      if (c == '$' && i + 1 < cmd.size() && cmd[i + 1] == '(') {
        segments.push_back(cmd.substr(seg_start, i - seg_start));
        ++subst_depth;
        ++i;
        seg_start = i + 1;
        continue;
      }
      if (c == ')' && subst_depth > 0) {
        segments.push_back(cmd.substr(seg_start, i - seg_start));
        --subst_depth;
        seg_start = i + 1;
        continue;
      }
      if (!in_dquote && (c == ';' || c == '|' || c == '&' || c == '\n' ||
                         c == '(' || c == ')')) {
        segments.push_back(cmd.substr(seg_start, i - seg_start));
        seg_start = i + 1;
        continue;
      }
    }
  }
  segments.push_back(cmd.substr(seg_start));

  for (std::string_view seg : segments) {
    const auto words = util::SplitShellWords(seg);
    bool expect_bin = true;
    std::string active_wrapper;
    bool skip_wrapper_opt_arg = false;
    bool next_is_shell_code = false;
    bool timeout_needs_duration = false;

    for (const auto& w : words) {
      if (IsSensitiveCommandArg(w, workspace_dir)) {
        return true;
      }
      if (next_is_shell_code) {
        next_is_shell_code = false;
        if (HasSensitiveCommandAccess(w, workspace_dir, depth + 1)) {
          return true;
        }
        continue;
      }
      if (expect_bin) {
        if (skip_wrapper_opt_arg) {
          skip_wrapper_opt_arg = false;
          if (active_wrapper == "env" &&
              HasSensitiveCommandAccess(w, workspace_dir, depth + 1)) {
            return true;
          }
          continue;
        }
        // Skip wrapper flags like `env -i`, `sudo -u root`, `timeout -k 5 10`.
        if (!active_wrapper.empty() && w.starts_with('-') && w != "--") {
          if (active_wrapper == "env") {
            if (w == "-u" || w == "--unset" || w == "-C" || w == "--chdir" ||
                w == "-S" || w == "--split-string" || w == "-a" ||
                w == "--argv0") {
              skip_wrapper_opt_arg = true;
            } else if (w.starts_with("-S") && w.size() > 2) {
              if (HasSensitiveCommandAccess(std::string_view(w).substr(2),
                                            workspace_dir, depth + 1)) {
                return true;
              }
            }
          } else if (active_wrapper == "sudo") {
            if (w == "-u" || w == "-g" || w == "-C" || w == "-D" ||
                w == "-h" || w == "-p" || w == "-r" || w == "-t" ||
                w == "-U") {
              skip_wrapper_opt_arg = true;
            }
          } else if (active_wrapper == "timeout") {
            if (w == "-k" || w == "--kill-after" || w == "-s" ||
                w == "--signal") {
              skip_wrapper_opt_arg = true;
            }
          } else if (active_wrapper == "nice") {
            if (w == "-n" || w == "--adjustment") {
              skip_wrapper_opt_arg = true;
            }
          }
          continue;
        }
        if (!active_wrapper.empty() && w == "--") {
          active_wrapper.clear();
          continue;
        }
        if (timeout_needs_duration) {
          timeout_needs_duration = false;
          active_wrapper.clear();
          continue;
        }
        // Skip leading VAR=VAL env assignments.
        const size_t eq = w.find('=');
        if (eq != std::string::npos && eq > 0 &&
            w.find('/') == std::string::npos) {
          continue;
        }
        // Strip glued redirection from leading command token (e.g. "pass<foo").
        std::string_view bin_tok = w;
        if (const size_t rp = bin_tok.find_first_of("<>");
            rp != std::string_view::npos) {
          bin_tok = bin_tok.substr(0, rp);
        }
        const std::string bin =
            util::ToLowerAscii(fs::path(bin_tok).filename().string());
        if (bin == "env" || bin == "sudo" || bin == "command" ||
            bin == "exec" || bin == "nohup" || bin == "time" ||
            bin == "nice" || bin == "ionice" || bin == "timeout" ||
            bin == "setsid" || bin == "stdbuf") {
          active_wrapper = bin;
          timeout_needs_duration = (bin == "timeout");
          continue;
        }
        expect_bin = false;
        active_wrapper.clear();
        if (bin == "pass") {
          return true;
        }
        if (bin == "sh" || bin == "bash" || bin == "dash" || bin == "zsh" ||
            bin == "ash" || bin == "ksh") {
          active_wrapper = "shell";
        }
      } else if (active_wrapper == "shell") {
        if (w == "-c" || (w.starts_with('-') && !w.starts_with("--") &&
                          w.find('c') != std::string::npos)) {
          next_is_shell_code = true;
        }
      }
    }
  }
  return false;
}

bool RuleMatches(const PolicyRule& rule,
                 std::string_view tool_name,
                 std::string_view target_arg,
                 bool is_path_arg,
                 const fs::path& workspace_dir) {
  if (!MatchGlobImpl(rule.tool_glob, tool_name, /*star_matches_slash=*/true)) {
    return false;
  }
  if (rule.arg_globs.empty()) {
    return true;
  }
  if (rule.exact_arg_match) {
    for (const auto& raw_pat : rule.arg_globs) {
      if (raw_pat == target_arg) {
        return true;
      }
    }
    return false;
  }
  const bool is_cmd_tool =
      (tool_name == "run_command" || tool_name == "read_secret");
  const bool chained_cmd = is_cmd_tool && HasShellChaining(target_arg);
  std::string rel_arg;
  if (is_path_arg && !workspace_dir.empty()) {
    std::error_code ec;
    const fs::path ws_canon = fs::weakly_canonical(workspace_dir, ec);
    const fs::path base = ec ? workspace_dir.lexically_normal() : ws_canon;
    const fs::path rel = fs::path(target_arg).lexically_relative(base);
    if (!rel.empty() && !rel.generic_string().starts_with("..")) {
      rel_arg = rel.generic_string();
    }
  }
  for (const auto& raw_pat : rule.arg_globs) {
    const std::string pat = is_path_arg ? ExpandTildeStr(raw_pat) : raw_pat;
    const bool has_wild =
        (pat.find('*') != std::string::npos || pat.find('?') != std::string::npos);
    // Wildcard Allow rules must never auto-approve chained shell commands.
    if (is_cmd_tool && rule.effect == PolicyEffect::Allow && has_wild &&
        chained_cmd) {
      continue;
    }
    if (MatchGlobImpl(pat, target_arg, /*star_matches_slash=*/!is_path_arg)) {
      return true;
    }
    // Allow "<cmd> *" patterns to match bare "<cmd>" with no trailing args.
    if (is_cmd_tool && pat.size() >= 2 && pat.ends_with(" *") &&
        target_arg == std::string_view(pat).substr(0, pat.size() - 2)) {
      return true;
    }
    if (is_path_arg && !rel_arg.empty() &&
        MatchGlobImpl(pat, rel_arg, /*star_matches_slash=*/false)) {
      return true;
    }
  }
  return false;
}

}  // namespace

PolicyEngine::PolicyEngine(std::vector<PolicyRule> rules)
    : rules_(std::move(rules)) {}

std::vector<PolicyRule> PolicyEngine::ParsePermissionLines(
    const std::vector<std::string>& lines) {
  std::vector<PolicyRule> out;
  for (const auto& raw_line : lines) {
    std::string_view line = util::TrimAllWs(raw_line);
    if (line.empty() || line.starts_with('#')) {
      continue;
    }
    if (line.starts_with("- ") || line.starts_with("+ ")) {
      line = util::TrimAllWs(line.substr(2));
    }
    size_t sep = line.find("::");
    size_t sep_len = 2;
    if (sep == std::string_view::npos) {
      sep = line.find(':');
      sep_len = 1;
    }
    if (sep == std::string_view::npos) {
      continue;
    }
    const std::string_view eff_sv = util::TrimAllWs(line.substr(0, sep));
    PolicyEffect effect = PolicyEffect::Ask;
    if (util::EqualsIgnoreCaseAscii(eff_sv, "allow")) {
      effect = PolicyEffect::Allow;
    } else if (util::EqualsIgnoreCaseAscii(eff_sv, "ask")) {
      effect = PolicyEffect::Ask;
    } else if (util::EqualsIgnoreCaseAscii(eff_sv, "deny")) {
      effect = PolicyEffect::Deny;
    } else {
      continue;
    }
    const std::string_view rhs = util::TrimAllWs(line.substr(sep + sep_len));
    if (rhs.empty()) {
      continue;
    }
    // Check if RHS has quoted arg globs: `<tool_glob> "arg1", "arg2"`.
    const size_t first_quote = rhs.find('"');
    if (first_quote != std::string_view::npos) {
      const std::string_view tool = util::TrimAllWs(rhs.substr(0, first_quote));
      if (tool.empty()) {
        continue;
      }
      PolicyRule rule;
      rule.effect = effect;
      rule.tool_glob.assign(tool);
      size_t pos = first_quote;
      while (pos < rhs.size()) {
        const size_t q1 = rhs.find('"', pos);
        if (q1 == std::string_view::npos) {
          break;
        }
        std::string pat;
        size_t i = q1 + 1;
        while (i < rhs.size() && rhs[i] != '"') {
          if (rhs[i] == '\\' && i + 1 < rhs.size()) {
            ++i;
          }
          pat.push_back(rhs[i++]);
        }
        if (!pat.empty()) {
          rule.arg_globs.push_back(std::move(pat));
        }
        pos = (i < rhs.size()) ? (i + 1) : rhs.size();
      }
      out.push_back(std::move(rule));
      continue;
    }
    // Otherwise comma-separated tool globs: `read_file, list_dir, grep`.
    size_t pos = 0;
    while (pos <= rhs.size()) {
      const size_t comma = rhs.find(',', pos);
      const std::string_view tok = util::TrimAllWs(
          (comma == std::string_view::npos) ? rhs.substr(pos)
                                            : rhs.substr(pos, comma - pos));
      if (!tok.empty()) {
        out.push_back({effect, std::string(tok), {}});
      }
      if (comma == std::string_view::npos) {
        break;
      }
      pos = comma + 1;
    }
  }
  return out;
}

PolicyEngine PolicyEngine::FromGlobalConfig(const GlobalConfig& cfg) {
  return PolicyEngine(ParsePermissionLines(cfg.permission_lines));
}

bool PolicyEngine::IsHardDeniedPath(const fs::path& path) {
  std::error_code ec;
  const fs::path canon = fs::weakly_canonical(path, ec);
  const fs::path norm = ec ? path.lexically_normal() : canon;

  if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
    const fs::path h(home);
    if (IsPathUnder(norm, h / ".password-store") ||
        IsPathUnder(norm, h / ".ssh") ||
        IsPathUnder(norm, h / ".gnupg")) {
      return true;
    }
  }
  if (const char* pdir = std::getenv("PASSWORD_STORE_DIR");
      pdir && pdir[0] != '\0' && IsPathUnder(norm, fs::path(pdir))) {
    return true;
  }
  if (const char* gdir = std::getenv("GNUPGHOME");
      gdir && gdir[0] != '\0' && IsPathUnder(norm, fs::path(gdir))) {
    return true;
  }
  const std::string fname = util::ToLowerAscii(norm.filename().string());
  if (fname == ".env" ||
      (fname.starts_with(".env.") && fname != ".env.example" &&
       fname != ".env.sample" && fname != ".env.template")) {
    return true;
  }
  return false;
}

std::string PolicyEngine::SuggestApprovalPattern(std::string_view tool_name,
                                                 const nlohmann::json& args) {
  if ((tool_name != "run_command" && tool_name != "read_secret") ||
      !args.is_object() || !args.contains("command") ||
      !args["command"].is_string()) {
    return std::string(tool_name);
  }
  const std::string_view cmd = util::TrimAllWs(args["command"].get_ref<const std::string&>());
  if (cmd.empty()) {
    return std::string(tool_name);
  }
  // Never broaden read_secret approval patterns into wildcard globs like "pass *".
  if (tool_name == "read_secret") {
    return std::string(cmd);
  }
  if (HasShellChaining(cmd)) {
    return std::string(cmd);
  }
  // Extract first 1-2 safe command tokens (e.g. "cmake --build *", "git status*").
  std::vector<std::string_view> toks;
  size_t pos = 0;
  while (pos < cmd.size() && toks.size() < 3) {
    while (pos < cmd.size() && (cmd[pos] == ' ' || cmd[pos] == '\t')) {
      ++pos;
    }
    const size_t start = pos;
    while (pos < cmd.size() && cmd[pos] != ' ' && cmd[pos] != '\t') {
      ++pos;
    }
    if (pos > start) {
      toks.push_back(cmd.substr(start, pos - start));
    }
  }
  if (toks.empty()) {
    return std::string(tool_name);
  }
  // Never generalize bare shells, interpreters, or destructive/exec wrappers.
  const std::string bin = util::ToLowerAscii(fs::path(toks[0]).filename().string());
  if (toks[0].find('=') != std::string_view::npos ||
      toks[0].find('*') != std::string_view::npos ||
      toks[0].find('?') != std::string_view::npos ||
      bin == "sh" || bin == "bash" || bin == "zsh" || bin == "dash" ||
      bin == "ash" || bin == "ksh" || bin == "fish" || bin == "eval" ||
      bin == "exec" || bin == "command" || bin == "nohup" || bin == "time" ||
      bin == "timeout" || bin == "nice" || bin == "setsid" ||
      bin.starts_with("python") || bin == "perl" || bin == "ruby" ||
      bin == "node" || bin == "php" || bin == "lua" || bin == "awk" ||
      bin == "env" || bin == "xargs" || bin == "find" || bin == "rm" ||
      bin == "sudo" || bin == "chmod" || bin == "chown" || bin == "dd" ||
      bin == "curl" || bin == "wget" || bin == "ssh" || bin == "scp" ||
      bin == "nc" || bin == "ncat" || bin == "socat") {
    return std::string(cmd);
  }
  if (toks.size() >= 2 && !toks[1].starts_with('/') &&
      toks[1].find('\'') == std::string_view::npos &&
      toks[1].find('"') == std::string_view::npos) {
    return std::string(toks[0]) + " " + std::string(toks[1]) + " *";
  }
  return std::string(toks[0]) + " *";
}

PolicyDecision PolicyEngine::Evaluate(
    std::string_view tool_name,
    const nlohmann::json& args,
    bool tool_requires_approval,
    const fs::path& workspace_dir,
    bool plan_mode,
    ToolApprovalMode approval_mode,
    const std::vector<PolicyRule>& session_rules,
    std::optional<bool> tool_is_mutating) const {
  PolicyDecision dec;
  dec.suggested_pattern = SuggestApprovalPattern(tool_name, args);
  const bool is_mutating = tool_is_mutating.value_or(tool_requires_approval);

  bool is_path_arg = false;
  const std::string target_arg =
      ExtractTargetArg(tool_name, args, workspace_dir, is_path_arg);

  // 1. Hard-coded secret guard.
  if (is_path_arg && !target_arg.empty() && IsHardDeniedPath(target_arg)) {
    dec.effect = PolicyEffect::Deny;
    dec.reason = "blocked by sensitive-path policy: " + target_arg;
    return dec;
  }
  if (tool_name == "run_command" &&
      HasSensitiveCommandAccess(target_arg, workspace_dir)) {
    dec.effect = PolicyEffect::Deny;
    dec.reason =
        "blocked by sensitive-credential command policy (use read_secret instead)";
    return dec;
  }

  // 2. Plan Mode (read-only).
  if (plan_mode && is_mutating) {
    dec.effect = PolicyEffect::Deny;
    dec.reason = "tool blocked in Plan Mode (read-only): " + std::string(tool_name);
    return dec;
  }

  // 3. Scheduled readonly mode.
  if (approval_mode == ToolApprovalMode::Readonly && is_mutating) {
    dec.effect = PolicyEffect::Deny;
    dec.reason = "tool denied by SCHEDULE_TOOLS=readonly: " + std::string(tool_name);
    return dec;
  }

  // 4. Explicit deny rules from config.org always take precedence.
  // For read_secret (which executes shell commands outside bwrap), also enforce
  // explicit deny rules authored for run_command so they cannot be bypassed.
  for (const auto& rule : rules_) {
    if (rule.effect == PolicyEffect::Deny &&
        (RuleMatches(rule, tool_name, target_arg, is_path_arg, workspace_dir) ||
         (tool_name == "read_secret" &&
          RuleMatches(rule, "run_command", target_arg, is_path_arg,
                      workspace_dir)))) {
      dec.effect = PolicyEffect::Deny;
      dec.reason = "denied by config.org permission rule for " + std::string(tool_name);
      return dec;
    }
  }

  // 5. Dynamic session rules approved during this session.
  for (const auto& rule : session_rules) {
    if (rule.effect == PolicyEffect::Allow &&
        RuleMatches(rule, tool_name, target_arg, is_path_arg, workspace_dir)) {
      dec.effect = PolicyEffect::Allow;
      return dec;
    }
  }

  // 6. Ordered allow/ask rules from config.org (first match wins).
  // In Auto/Dangerous approval mode, explicit `deny:` rules (step 4) and
  // hard-coded secret guards (step 1) still apply, while `ask:` rules are
  // auto-approved without prompting — EXCEPT `read_secret`, which runs
  // unsandboxed shell commands with unstripped env and must remain explicitly
  // approved unless an explicit `allow: read_secret` rule exists.
  const bool allow_auto_upgrade =
      (approval_mode == ToolApprovalMode::Auto && tool_name != "read_secret");
  for (const auto& rule : rules_) {
    if (rule.effect != PolicyEffect::Deny &&
        RuleMatches(rule, tool_name, target_arg, is_path_arg, workspace_dir)) {
      dec.effect = (allow_auto_upgrade && rule.effect == PolicyEffect::Ask)
                       ? PolicyEffect::Allow
                       : rule.effect;
      return dec;
    }
  }

  // 7. Default fallback.
  if (!tool_requires_approval || allow_auto_upgrade) {
    dec.effect = PolicyEffect::Allow;
  } else {
    dec.effect = PolicyEffect::Ask;
  }
  return dec;
}

}  // namespace orgness::llm
