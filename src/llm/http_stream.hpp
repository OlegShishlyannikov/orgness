#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace orgness::llm {

struct RetryPolicy {
  int max_retries = 3;
  int base_delay_ms = 500;
  int max_delay_ms = 16000;
};

struct HttpRequest {
  std::string url;
  std::vector<std::string> headers;  // "Name: value" lines; never echoed in errors.
  std::string body;
  long connect_timeout_sec = 20;
  RetryPolicy retry = {};
};

struct HttpResponse {
  int status_code = 0;
  bool cancelled = false;
  std::string error_body;     // Non-2xx body capped at 16 KB.
  std::string transport_err;  // Non-empty on libcurl failure.
  int retry_after_sec = -1;   // Parsed from Retry-After header when present.
  int attempts = 1;
};

// Process-wide single-init guard for libcurl (safe to call from main() and any
// HTTP worker; guarantees curl_global_init() executes exactly once).
void EnsureCurlGlobalInitialized();

HttpResponse HttpPostSse(
    const HttpRequest& req,
    const std::function<bool()>& cancelled,
    const std::function<void(std::string_view event, std::string_view data)>&
        on_sse);

std::string ExtractHttpErrorMessage(const HttpResponse& resp);

}  // namespace orgness::llm
