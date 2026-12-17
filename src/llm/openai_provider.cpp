#include "llm/provider.hpp"
#include "llm/http_stream.hpp"

#include <cctype>
#include <map>
#include <string>
#include <utility>

namespace orgness::llm {

namespace {

bool IsDeepSeekEndpoint(const ResolvedConfig& config) {
  if (config.provider_name == "deepseek") {
    return true;
  }
  std::string low;
  low.reserve(config.base_url.size());
  for (char c : config.base_url) {
    low.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return low.find("://api.deepseek.com") != std::string::npos;
}

}  // namespace

nlohmann::json BuildOpenAiRequestJson(const ResolvedConfig& config,
                                      std::string_view system_prompt,
                                      const std::vector<Message>& messages,
                                      const std::vector<ToolSpec>& tools,
                                      bool include_stream_options) {
  nlohmann::json payload;
  payload["model"] = config.model;
  payload["stream"] = true;
  if (include_stream_options) {
    payload["stream_options"] = {{"include_usage", true}};
  }
  if (config.temperature.has_value()) {
    payload["temperature"] = *config.temperature;
  }
  if (config.max_tokens.has_value()) {
    payload["max_tokens"] = *config.max_tokens;
  }
  const bool is_deepseek = IsDeepSeekEndpoint(config);
  const bool deepseek_thinking =
      is_deepseek && config.reasoning_effort.has_value() &&
      *config.reasoning_effort != "none";
  if (config.reasoning_effort.has_value()) {
    payload["reasoning_effort"] = *config.reasoning_effort;
    if (is_deepseek) {
      payload["thinking"] = {
          {"type", (*config.reasoning_effort == "none") ? "disabled" : "enabled"}};
    }
  }

  nlohmann::json jmsgs = nlohmann::json::array();
  if (!system_prompt.empty()) {
    jmsgs.push_back({{"role", "system"}, {"content", system_prompt}});
  }
  for (const auto& m : messages) {
    if (m.role == Role::User) {
      if (m.images.empty()) {
        jmsgs.push_back({{"role", "user"}, {"content", m.text}});
      } else {
        nlohmann::json parts = nlohmann::json::array();
        if (!m.text.empty()) {
          parts.push_back({{"type", "text"}, {"text", m.text}});
        }
        for (const auto& img : m.images) {
          parts.push_back(
              {{"type", "image_url"},
               {"image_url",
                {{"url", "data:" + img.mime_type + ";base64," + img.base64_data}}}});
        }
        jmsgs.push_back({{"role", "user"}, {"content", std::move(parts)}});
      }
    } else if (m.role == Role::Assistant) {
      nlohmann::json am;
      am["role"] = "assistant";
      if (!m.text.empty() || m.tool_calls.empty()) {
        am["content"] = m.text;
      } else {
        am["content"] = nullptr;
      }
      if (!m.thinking.empty() || (deepseek_thinking && !m.tool_calls.empty())) {
        am["reasoning_content"] = m.thinking;
      }
      if (!m.tool_calls.empty()) {
        nlohmann::json tcs = nlohmann::json::array();
        for (const auto& tc : m.tool_calls) {
          tcs.push_back({
              {"id", tc.id},
              {"type", "function"},
              {"function",
               {{"name", tc.name},
                {"arguments", tc.arguments_json.empty() ? "{}" : tc.arguments_json}}},
          });
        }
        am["tool_calls"] = std::move(tcs);
      }
      jmsgs.push_back(std::move(am));
    } else if (m.role == Role::Tool) {
      nlohmann::json tm = {
          {"role", "tool"},
          {"tool_call_id", m.tool_call_id},
          {"content", m.text},
      };
      if (!m.tool_name.empty()) {
        tm["name"] = m.tool_name;
      }
      jmsgs.push_back(std::move(tm));
    }
  }
  payload["messages"] = std::move(jmsgs);

  if (!tools.empty()) {
    nlohmann::json jtools = nlohmann::json::array();
    for (const auto& t : tools) {
      jtools.push_back({
          {"type", "function"},
          {"function",
           {{"name", t.name},
            {"description", t.description},
            {"parameters", t.input_schema}}},
      });
    }
    payload["tools"] = std::move(jtools);
  }
  return payload;
}

namespace {

class OpenAiProvider final : public LlmProvider {
 public:
  TurnResult StreamTurn(
      const ResolvedConfig& config,
      std::string_view api_key,
      std::string_view system_prompt,
      const std::vector<Message>& messages,
      const std::vector<ToolSpec>& tools,
      const std::function<bool()>& cancelled,
      const std::function<void(const StreamEvent&)>& on_event) override {
    auto attempt = [&](bool include_stream_options) -> std::pair<TurnResult, HttpResponse> {
      HttpRequest req;
      req.url = config.base_url + "/chat/completions";
      req.headers.emplace_back("Content-Type: application/json");
      req.headers.emplace_back("Accept: text/event-stream");
      if (!api_key.empty()) {
        req.headers.emplace_back("Authorization: Bearer " + std::string(api_key));
      }
      req.body = BuildOpenAiRequestJson(config, system_prompt, messages, tools,
                                        include_stream_options)
                     .dump(-1, ' ', false,
                           nlohmann::json::error_handler_t::replace);

      TurnResult result;
      std::map<int, ToolCall> pending_calls;
      std::string finish_reason;
      std::string stream_error;

      HttpResponse resp = HttpPostSse(
          req, cancelled, [&](std::string_view, std::string_view data) {
            if (data == "[DONE]" || data.empty() || !stream_error.empty()) {
              return;
            }
            const auto j = nlohmann::json::parse(data, nullptr, false);
            if (j.is_discarded() || !j.is_object()) {
              return;
            }
            if (j.contains("error") && !j["error"].is_null()) {
              if (j["error"].is_object() && j["error"].contains("message") &&
                  j["error"]["message"].is_string()) {
                stream_error = j["error"]["message"].get<std::string>();
              } else {
                stream_error = j["error"].dump();
              }
              return;
            }
            if (j.contains("usage") && j["usage"].is_object()) {
              const auto& u = j["usage"];
              if (u.contains("prompt_tokens") && u["prompt_tokens"].is_number_integer()) {
                result.usage.input_tokens = u["prompt_tokens"].get<int64_t>();
              }
              if (u.contains("completion_tokens") &&
                  u["completion_tokens"].is_number_integer()) {
                result.usage.output_tokens = u["completion_tokens"].get<int64_t>();
              }
              if (u.contains("prompt_tokens_details") &&
                  u["prompt_tokens_details"].is_object()) {
                const auto& d = u["prompt_tokens_details"];
                if (d.contains("cached_tokens") &&
                    d["cached_tokens"].is_number_integer()) {
                  result.usage.cache_read_tokens = d["cached_tokens"].get<int64_t>();
                }
              } else if (u.contains("prompt_cache_hit_tokens") &&
                         u["prompt_cache_hit_tokens"].is_number_integer()) {
                // DeepSeek reports cached input tokens under this top-level field.
                result.usage.cache_read_tokens =
                    u["prompt_cache_hit_tokens"].get<int64_t>();
              }
              if (on_event) {
                StreamEvent ev;
                ev.kind = StreamEvent::Kind::UsageUpdate;
                ev.usage = result.usage;
                on_event(ev);
              }
            }
            if (!j.contains("choices") || !j["choices"].is_array() ||
                j["choices"].empty()) {
              return;
            }
            const auto& choice = j["choices"][0];
            if (!choice.is_object()) {
              return;
            }
            if (choice.contains("delta") && choice["delta"].is_object()) {
              const auto& delta = choice["delta"];
              auto handle_reasoning = [&](const char* field) {
                if (delta.contains(field) && delta[field].is_string()) {
                  const std::string piece = delta[field].get<std::string>();
                  if (!piece.empty()) {
                    result.thinking += piece;
                    if (on_event) {
                      StreamEvent ev;
                      ev.kind = StreamEvent::Kind::ThinkingDelta;
                      ev.text = piece;
                      on_event(ev);
                    }
                  }
                }
              };
              handle_reasoning("reasoning_content");
              handle_reasoning("reasoning");

              if (delta.contains("content") && delta["content"].is_string()) {
                const std::string piece = delta["content"].get<std::string>();
                if (!piece.empty()) {
                  result.text += piece;
                  if (on_event) {
                    StreamEvent ev;
                    ev.kind = StreamEvent::Kind::TextDelta;
                    ev.text = piece;
                    on_event(ev);
                  }
                }
              }
              if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
                for (const auto& tc : delta["tool_calls"]) {
                  if (!tc.is_object()) continue;
                  const int idx = tc.value("index", 0);
                  ToolCall& slot = pending_calls[idx];
                  if (tc.contains("id") && tc["id"].is_string()) {
                    slot.id += tc["id"].get<std::string>();
                  }
                  if (tc.contains("function") && tc["function"].is_object()) {
                    const auto& fn = tc["function"];
                    if (fn.contains("name") && fn["name"].is_string()) {
                      slot.name += fn["name"].get<std::string>();
                    }
                    if (fn.contains("arguments") && fn["arguments"].is_string()) {
                      slot.arguments_json += fn["arguments"].get<std::string>();
                    }
                  }
                }
              }
            }
            if (choice.contains("finish_reason") &&
                choice["finish_reason"].is_string()) {
              finish_reason = choice["finish_reason"].get<std::string>();
            }
          });

      result.http_status = resp.status_code;
      if (resp.cancelled) {
        result.stop_reason = StopReason::Cancelled;
        return {std::move(result), std::move(resp)};
      }
      if (!stream_error.empty()) {
        result.stop_reason = StopReason::Error;
        result.error = std::move(stream_error);
        return {std::move(result), std::move(resp)};
      }
      if (!resp.transport_err.empty() || resp.status_code < 200 ||
          resp.status_code >= 300) {
        result.stop_reason = StopReason::Error;
        result.error = ExtractHttpErrorMessage(resp);
        return {std::move(result), std::move(resp)};
      }

      int seq = 0;
      for (auto& [idx, tc] : pending_calls) {
        (void)idx;
        if (tc.name.empty()) continue;
        if (tc.id.empty()) {
          tc.id = "call_" + std::to_string(++seq);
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
      if (finish_reason == "tool_calls" || !result.tool_calls.empty()) {
        result.stop_reason = StopReason::ToolUse;
      } else if (finish_reason == "length") {
        result.stop_reason = StopReason::MaxTokens;
      } else {
        result.stop_reason = StopReason::EndTurn;
      }
      return {std::move(result), std::move(resp)};
    };

    auto [first, resp] = attempt(/*include_stream_options=*/true);
    if (first.stop_reason == StopReason::Error && resp.status_code == 400 &&
        resp.error_body.find("stream_options") != std::string::npos) {
      return attempt(/*include_stream_options=*/false).first;
    }
    return first;
  }
};

}  // namespace

std::unique_ptr<LlmProvider> MakeAnthropicProvider();

std::unique_ptr<LlmProvider> MakeProvider(WireProtocol protocol) {
  if (protocol == WireProtocol::AnthropicMessages) {
    return MakeAnthropicProvider();
  }
  return std::make_unique<OpenAiProvider>();
}

}  // namespace orgness::llm
