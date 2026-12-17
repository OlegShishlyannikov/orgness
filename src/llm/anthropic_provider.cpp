#include "llm/provider.hpp"
#include "llm/http_stream.hpp"

#include <map>
#include <string>
#include <utility>

namespace orgness::llm {

nlohmann::json BuildAnthropicRequestJson(const ResolvedConfig& config,
                                         std::string_view system_prompt,
                                         const std::vector<Message>& messages,
                                         const std::vector<ToolSpec>& tools) {
  nlohmann::json payload;
  payload["model"] = config.model;
  payload["stream"] = true;
  const int max_tokens = config.max_tokens.value_or(8192);
  payload["max_tokens"] = max_tokens;
  if (!system_prompt.empty()) {
    payload["system"] = nlohmann::json::array({{
        {"type", "text"},
        {"text", system_prompt},
        {"cache_control", {{"type", "ephemeral"}}},
    }});
  }
  const bool thinking_enabled =
      config.thinking_budget.has_value() && *config.thinking_budget >= 1024 &&
      *config.thinking_budget < max_tokens;
  if (thinking_enabled) {
    payload["thinking"] = {{"type", "enabled"},
                           {"budget_tokens", *config.thinking_budget}};
  } else if (config.temperature.has_value()) {
    payload["temperature"] = *config.temperature;
  }

  nlohmann::json jmsgs = nlohmann::json::array();
  auto append_user_blocks = [&](nlohmann::json blocks) {
    if (!jmsgs.empty() && jmsgs.back()["role"] == "user" &&
        jmsgs.back()["content"].is_array()) {
      for (auto& b : blocks) {
        jmsgs.back()["content"].push_back(std::move(b));
      }
      return;
    }
    jmsgs.push_back({{"role", "user"}, {"content", std::move(blocks)}});
  };

  for (const auto& m : messages) {
    if (m.role == Role::User) {
      nlohmann::json blocks = nlohmann::json::array();
      for (const auto& img : m.images) {
        blocks.push_back({
            {"type", "image"},
            {"source",
             {{"type", "base64"},
              {"media_type", img.mime_type},
              {"data", img.base64_data}}},
        });
      }
      if (!m.text.empty() || blocks.empty()) {
        blocks.push_back({{"type", "text"}, {"text", m.text}});
      }
      append_user_blocks(std::move(blocks));
    } else if (m.role == Role::Tool) {
      nlohmann::json tr = {
          {"type", "tool_result"},
          {"tool_use_id", m.tool_call_id},
          {"content", m.text},
      };
      if (m.is_tool_error) {
        tr["is_error"] = true;
      }
      nlohmann::json blocks = nlohmann::json::array();
      blocks.push_back(std::move(tr));
      append_user_blocks(std::move(blocks));
    } else if (m.role == Role::Assistant) {
      nlohmann::json blocks = nlohmann::json::array();
      if (!m.thinking.empty() && !m.thinking_signature.empty()) {
        blocks.push_back({
            {"type", "thinking"},
            {"thinking", m.thinking},
            {"signature", m.thinking_signature},
        });
      }
      if (!m.text.empty()) {
        blocks.push_back({{"type", "text"}, {"text", m.text}});
      }
      for (const auto& tc : m.tool_calls) {
        nlohmann::json input =
            nlohmann::json::parse(tc.arguments_json, nullptr, false);
        if (input.is_discarded() || !input.is_object()) {
          input = nlohmann::json::object();
        }
        blocks.push_back({
            {"type", "tool_use"},
            {"id", tc.id},
            {"name", tc.name},
            {"input", std::move(input)},
        });
      }
      if (!blocks.empty()) {
        jmsgs.push_back({{"role", "assistant"}, {"content", std::move(blocks)}});
      }
    }
  }
  if (jmsgs.size() >= 2) {
    auto& prev_msg = jmsgs[jmsgs.size() - 2];
    if (prev_msg.contains("content") && prev_msg["content"].is_array() &&
        !prev_msg["content"].empty() && prev_msg["content"].back().is_object()) {
      prev_msg["content"].back()["cache_control"] = {{"type", "ephemeral"}};
    }
  }
  payload["messages"] = std::move(jmsgs);

  if (!tools.empty()) {
    nlohmann::json jtools = nlohmann::json::array();
    for (const auto& t : tools) {
      jtools.push_back({
          {"name", t.name},
          {"description", t.description},
          {"input_schema", t.input_schema},
      });
    }
    jtools.back()["cache_control"] = {{"type", "ephemeral"}};
    payload["tools"] = std::move(jtools);
  }
  return payload;
}

namespace {

class AnthropicProvider final : public LlmProvider {
 public:
  TurnResult StreamTurn(
      const ResolvedConfig& config,
      std::string_view api_key,
      std::string_view system_prompt,
      const std::vector<Message>& messages,
      const std::vector<ToolSpec>& tools,
      const std::function<bool()>& cancelled,
      const std::function<void(const StreamEvent&)>& on_event) override {
    HttpRequest req;
    req.url = config.base_url.ends_with("/v1")
                  ? (config.base_url + "/messages")
                  : (config.base_url + "/v1/messages");
    req.headers.emplace_back("content-type: application/json");
    req.headers.emplace_back("accept: text/event-stream");
    req.headers.emplace_back("anthropic-version: 2023-06-01");
    if (!api_key.empty()) {
      req.headers.emplace_back("x-api-key: " + std::string(api_key));
    }
    req.body = BuildAnthropicRequestJson(config, system_prompt, messages, tools)
                   .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);

    TurnResult result;
    std::map<int, ToolCall> pending_calls;
    std::string stop_reason;
    std::string stream_error;

    HttpResponse resp = HttpPostSse(
        req, cancelled, [&](std::string_view event, std::string_view data) {
          if (data.empty() || !stream_error.empty()) {
            return;
          }
          const auto j = nlohmann::json::parse(data, nullptr, false);
          if (j.is_discarded() || !j.is_object()) {
            return;
          }
          const std::string type =
              event.empty() ? j.value("type", std::string{}) : std::string(event);
          if (type == "error") {
            if (j.contains("error") && j["error"].is_object() &&
                j["error"].contains("message") &&
                j["error"]["message"].is_string()) {
              stream_error = j["error"]["message"].get<std::string>();
            } else {
              stream_error = j.dump();
            }
            return;
          }
          if (type == "message_start" && j.contains("message") &&
              j["message"].is_object()) {
            const auto& msg = j["message"];
            if (msg.contains("usage") && msg["usage"].is_object()) {
              const auto& u = msg["usage"];
              result.usage.input_tokens = u.value("input_tokens", int64_t{0});
              result.usage.cache_read_tokens =
                  u.value("cache_read_input_tokens", int64_t{0});
              result.usage.cache_write_tokens =
                  u.value("cache_creation_input_tokens", int64_t{0});
              if (on_event) {
                StreamEvent ev;
                ev.kind = StreamEvent::Kind::UsageUpdate;
                ev.usage = result.usage;
                on_event(ev);
              }
            }
            return;
          }
          if (type == "content_block_start" && j.contains("content_block") &&
              j["content_block"].is_object()) {
            const int idx = j.value("index", 0);
            const auto& blk = j["content_block"];
            if (blk.value("type", std::string{}) == "tool_use") {
              ToolCall tc;
              tc.id = blk.value("id", std::string{});
              tc.name = blk.value("name", std::string{});
              if (blk.contains("input") && blk["input"].is_object() &&
                  !blk["input"].empty()) {
                tc.arguments_json = blk["input"].dump();
              }
              pending_calls[idx] = std::move(tc);
            }
            return;
          }
          if (type == "content_block_delta" && j.contains("delta") &&
              j["delta"].is_object()) {
            const int idx = j.value("index", 0);
            const auto& d = j["delta"];
            const std::string dtype = d.value("type", std::string{});
            if (dtype == "text_delta" && d.contains("text") &&
                d["text"].is_string()) {
              const std::string piece = d["text"].get<std::string>();
              if (!piece.empty()) {
                result.text += piece;
                if (on_event) {
                  StreamEvent ev;
                  ev.kind = StreamEvent::Kind::TextDelta;
                  ev.text = piece;
                  on_event(ev);
                }
              }
            } else if (dtype == "thinking_delta" && d.contains("thinking") &&
                       d["thinking"].is_string()) {
              const std::string piece = d["thinking"].get<std::string>();
              if (!piece.empty()) {
                result.thinking += piece;
                if (on_event) {
                  StreamEvent ev;
                  ev.kind = StreamEvent::Kind::ThinkingDelta;
                  ev.text = piece;
                  on_event(ev);
                }
              }
            } else if (dtype == "signature_delta" && d.contains("signature") &&
                       d["signature"].is_string()) {
              result.thinking_signature += d["signature"].get<std::string>();
            } else if (dtype == "input_json_delta" &&
                       d.contains("partial_json") &&
                       d["partial_json"].is_string()) {
              if (auto it = pending_calls.find(idx); it != pending_calls.end()) {
                it->second.arguments_json += d["partial_json"].get<std::string>();
              }
            }
            return;
          }
          if (type == "message_delta") {
            if (j.contains("delta") && j["delta"].is_object() &&
                j["delta"].contains("stop_reason") &&
                j["delta"]["stop_reason"].is_string()) {
              stop_reason = j["delta"]["stop_reason"].get<std::string>();
            }
            if (j.contains("usage") && j["usage"].is_object()) {
              const auto& u = j["usage"];
              if (u.contains("output_tokens") &&
                  u["output_tokens"].is_number_integer()) {
                result.usage.output_tokens = u["output_tokens"].get<int64_t>();
              }
              if (on_event) {
                StreamEvent ev;
                ev.kind = StreamEvent::Kind::UsageUpdate;
                ev.usage = result.usage;
                on_event(ev);
              }
            }
          }
        });

    result.http_status = resp.status_code;
    if (resp.cancelled) {
      result.stop_reason = StopReason::Cancelled;
      return result;
    }
    if (!stream_error.empty()) {
      result.stop_reason = StopReason::Error;
      result.error = std::move(stream_error);
      return result;
    }
    if (!resp.transport_err.empty() || resp.status_code < 200 ||
        resp.status_code >= 300) {
      result.stop_reason = StopReason::Error;
      result.error = ExtractHttpErrorMessage(resp);
      return result;
    }

    int seq = 0;
    for (auto& [idx, tc] : pending_calls) {
      (void)idx;
      if (tc.name.empty()) continue;
      if (tc.id.empty()) {
        tc.id = "toolu_" + std::to_string(++seq);
      }
      if (tc.arguments_json.empty()) {
        tc.arguments_json = "{}";
      }
      if (on_event) {
        StreamEvent ev;
        ev.kind = StreamEvent::Kind::ToolCallReady;
        ev.tool_call = tc;
        on_event(ev);
      }
      result.tool_calls.push_back(std::move(tc));
    }
    if (stop_reason == "tool_use" || !result.tool_calls.empty()) {
      result.stop_reason = StopReason::ToolUse;
    } else if (stop_reason == "max_tokens") {
      result.stop_reason = StopReason::MaxTokens;
    } else {
      result.stop_reason = StopReason::EndTurn;
    }
    return result;
  }
};

}  // namespace

std::unique_ptr<LlmProvider> MakeAnthropicProvider() {
  return std::make_unique<AnthropicProvider>();
}

}  // namespace orgness::llm
