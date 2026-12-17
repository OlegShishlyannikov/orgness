#pragma once

#include "llm/runner.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace orgness::llm::detail {

inline constexpr auto kStreamThrottle = std::chrono::milliseconds(100);

// Tracks secrets resolved via read_secret (plus provider API keys) across a
// run and its child subagents, scrubbing accidental re-appearances from
// persisted logs, assistant text/thinking/titles, and hook payloads.
class RunSecretScrubber {
 public:
  struct StreamBuffer {
    std::string pending;
    void Clear() { pending.clear(); }
  };

  void Register(std::string_view raw) {
    AddCandidate(raw);
    // If the payload is JSON (e.g. `{"token":"abc1234","k":"v"}`), recursively
    // register every string value so single-line/nested JSON secrets are caught.
    const std::string_view raw_trimmed = util::TrimAllWs(raw);
    if (!raw_trimmed.empty() &&
        (raw_trimmed.front() == '{' || raw_trimmed.front() == '[')) {
      const auto parsed = nlohmann::json::parse(raw_trimmed, nullptr, false);
      if (!parsed.is_discarded()) {
        auto walk = [this](this auto&& self, const nlohmann::json& node) -> void {
          if (node.is_string()) {
            AddCandidate(node.get_ref<const std::string&>());
          } else if (node.is_array()) {
            for (const auto& el : node) {
              self(el);
            }
          } else if (node.is_object()) {
            for (const auto& [k, v] : node.items()) {
              (void)k;
              self(v);
            }
          }
        };
        walk(parsed);
      }
    }
    for (std::string_view line : util::SplitLinesView(raw)) {
      AddCandidate(line);
      const std::string_view trimmed = util::TrimAllWs(line);
      if (const size_t eq = trimmed.find('='); eq != std::string_view::npos) {
        AddCandidate(trimmed.substr(eq + 1));
      }
      if (const size_t col = trimmed.find(':'); col != std::string_view::npos) {
        AddCandidate(trimmed.substr(col + 1));
      }
    }
  }

  // Streaming scrubber with prefix holdback: holds back at most (max_len - 1)
  // trailing bytes that match a prefix of any registered secret so neither
  // partial secret prefixes leak nor shorter secrets mask longer ones across
  // chunk boundaries.
  void AppendStream(StreamBuffer& buf,
                    std::string& emitted,
                    std::string_view chunk) const {
    if (chunk.empty()) {
      return;
    }
    std::vector<std::string> snap;
    {
      const std::lock_guard<std::mutex> lk(mu_);
      if (secrets_.empty()) {
        if (!buf.pending.empty()) {
          emitted.append(buf.pending);
          buf.pending.clear();
        }
        emitted.append(chunk);
        return;
      }
      snap = secrets_;
    }
    buf.pending.append(chunk);
    const size_t hold = ComputeHoldback(buf.pending, snap);
    const size_t safe_len = buf.pending.size() - hold;
    if (safe_len > 0) {
      emitted.append(ScrubWithSnapshot(buf.pending.substr(0, safe_len), snap));
      buf.pending.erase(0, safe_len);
    }
  }

  void FlushStream(StreamBuffer& buf, std::string& emitted) const {
    if (buf.pending.empty()) {
      return;
    }
    emitted.append(Scrub(std::move(buf.pending)));
    buf.pending.clear();
  }

  // Backward-compatible in-place window scrubber for callers without a
  // StreamBuffer (e.g. unit tests / bounded ring buffers).
  void AppendAndScrub(std::string& target, std::string_view chunk) const {
    if (chunk.empty()) {
      return;
    }
    const size_t old_len = target.size();
    target.append(chunk);
    const std::lock_guard<std::mutex> lk(mu_);
    if (secrets_.empty()) {
      return;
    }
    const size_t max_len = secrets_.front().size();
    const size_t scan_start =
        (old_len + 1 > max_len) ? (old_len + 1 - max_len) : 0;
    for (const auto& secret : secrets_) {
      size_t pos = scan_start;
      while ((pos = target.find(secret, pos)) != std::string::npos) {
        target.replace(pos, secret.size(), "*****");
        pos += 5;
      }
    }
  }

  [[nodiscard]] std::string Scrub(std::string text) const {
    std::vector<std::string> snap;
    {
      const std::lock_guard<std::mutex> lk(mu_);
      if (secrets_.empty()) {
        return text;
      }
      snap = secrets_;
    }
    return ScrubWithSnapshot(std::move(text), snap);
  }

  [[nodiscard]] nlohmann::json ScrubJson(nlohmann::json j) const {
    std::vector<std::string> snap;
    {
      const std::lock_guard<std::mutex> lk(mu_);
      if (secrets_.empty()) {
        return j;
      }
      snap = secrets_;
    }
    auto walk = [&snap](this auto&& self, nlohmann::json& node) -> void {
      if (node.is_string()) {
        node = ScrubWithSnapshot(node.get<std::string>(), snap);
      } else if (node.is_array()) {
        for (auto& el : node) {
          self(el);
        }
      } else if (node.is_object()) {
        nlohmann::json rebuilt = nlohmann::json::object();
        bool any_key_changed = false;
        for (auto& [k, v] : node.items()) {
          self(v);
          const std::string safe_k = ScrubWithSnapshot(k, snap);
          if (safe_k != k) {
            any_key_changed = true;
          }
          rebuilt[safe_k] = std::move(v);
        }
        if (any_key_changed) {
          node = std::move(rebuilt);
        } else {
          node = std::move(rebuilt);
        }
      }
    };
    walk(j);
    return j;
  }

 private:
  static std::string ScrubWithSnapshot(std::string text,
                                       const std::vector<std::string>& snap) {
    for (const auto& secret : snap) {
      size_t pos = 0;
      while ((pos = text.find(secret, pos)) != std::string::npos) {
        text.replace(pos, secret.size(), "*****");
        pos += 5;
      }
    }
    return text;
  }

  static size_t ComputeHoldback(std::string_view buf,
                                const std::vector<std::string>& snap) {
    size_t hold = 0;
    for (const auto& secret : snap) {
      const size_t max_p = std::min(buf.size(), secret.size() - 1);
      for (size_t p = max_p; p > hold; --p) {
        if (buf.ends_with(std::string_view(secret).substr(0, p))) {
          hold = p;
          break;
        }
      }
    }
    return hold;
  }

  void AddLiteralLocked(std::string_view s) {
    if (s.size() < 4) {
      return;
    }
    if (std::ranges::find(secrets_, s) == secrets_.end()) {
      secrets_.emplace_back(s);
      // Longest first so shorter substrings never partially mask longer ones.
      std::ranges::sort(secrets_, [](const std::string& a,
                                     const std::string& b) {
        return a.size() > b.size();
      });
    }
  }

  void AddCandidate(std::string_view s) {
    s = util::TrimAllWs(s);
    while (!s.empty() && (s.back() == ',' || s.back() == ';')) {
      s.remove_suffix(1);
      s = util::TrimAllWs(s);
    }
    if (s.size() < 4) {
      return;
    }
    // Strip matched surrounding quotes (e.g. KEY="secret").
    if (s.size() >= 6 &&
        ((s.front() == '"' && s.back() == '"') ||
         (s.front() == '\'' && s.back() == '\''))) {
      AddCandidate(s.substr(1, s.size() - 2));
    }
    std::string json_escaped;
    try {
      const std::string dumped = nlohmann::json(util::SanitizeUtf8(s)).dump();
      if (dumped.size() >= 2 && dumped.front() == '"' && dumped.back() == '"') {
        json_escaped = dumped.substr(1, dumped.size() - 2);
      }
    } catch (...) {
    }
    const std::lock_guard<std::mutex> lk(mu_);
    AddLiteralLocked(s);
    if (!json_escaped.empty() && json_escaped != s) {
      AddLiteralLocked(json_escaped);
    }
  }

  mutable std::mutex mu_;
  std::vector<std::string> secrets_;
};

[[nodiscard]] ApprovalRequest BuildApprovalRequest(
    uint64_t id,
    const std::string& assistant_id,
    const ToolCall& tc,
    const std::filesystem::path& workspace_dir);

}  // namespace orgness::llm::detail
