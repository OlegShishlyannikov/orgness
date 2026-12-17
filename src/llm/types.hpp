#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace orgness::llm {

enum class WireProtocol {
  OpenAiChat,
  AnthropicMessages,
};

enum class Role {
  System,
  User,
  Assistant,
  Tool,
};

enum class StopReason {
  EndTurn,
  ToolUse,
  MaxTokens,
  Cancelled,
  Error,
};

struct ImageAttachment {
  std::string mime_type;
  std::string base64_data;
};

struct ToolCall {
  std::string id;
  std::string name;
  std::string arguments_json;
};

struct Message {
  Role role = Role::User;
  std::string text;
  std::vector<ImageAttachment> images;
  std::vector<ToolCall> tool_calls;
  std::string tool_call_id;
  std::string tool_name;
  bool is_tool_error = false;
  std::string thinking = {};
  std::string thinking_signature = {};
};

struct ToolSpec {
  std::string name;
  std::string description;
  nlohmann::json input_schema = nlohmann::json::object();
  bool requires_approval = false;
  // When set, overrides whether Plan Mode / SCHEDULE_TOOLS=readonly treats
  // this tool as mutating independently of interactive approval prompts
  // (e.g. MCP servers configured with :APPROVAL: auto are still mutating).
  std::optional<bool> is_mutating = std::nullopt;
};

struct Usage {
  int64_t input_tokens = 0;
  int64_t output_tokens = 0;
  int64_t cache_read_tokens = 0;
  int64_t cache_write_tokens = 0;

  void Add(const Usage& other) {
    input_tokens += other.input_tokens;
    output_tokens += other.output_tokens;
    cache_read_tokens += other.cache_read_tokens;
    cache_write_tokens += other.cache_write_tokens;
  }
};

struct StreamEvent {
  enum class Kind {
    ThinkingDelta,
    TextDelta,
    ToolCallReady,
    UsageUpdate,
  };
  Kind kind = Kind::TextDelta;
  std::string text;
  ToolCall tool_call;
  Usage usage;
};

struct TurnResult {
  std::string thinking;
  std::string text;
  std::vector<ToolCall> tool_calls;
  Usage usage;
  StopReason stop_reason = StopReason::EndTurn;
  int http_status = 0;
  std::string error;
  std::string thinking_signature = {};
};

}  // namespace orgness::llm
