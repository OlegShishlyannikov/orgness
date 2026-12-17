#include "llm/http_stream.hpp"
#include "llm/sse.hpp"
#include "util/log.hpp"
#include "util/text.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <random>
#include <thread>

namespace orgness::llm {

void EnsureCurlGlobalInitialized() {
  static std::once_flag g_curl_init_once;
  std::call_once(g_curl_init_once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

namespace {

constexpr size_t kMaxErrorBodyBytes = 16 * 1024;
constexpr long kStreamLowSpeedLimitBytesPerSec = 1L;
constexpr long kStreamLowSpeedTimeSec = 300L;

bool IsRetryableHttpStatus(int status) {
  return status == 408 || status == 429 || status == 500 || status == 502 ||
         status == 503 || status == 504 || status == 529;
}

bool IsRetryableCurlCode(CURLcode rc) {
  switch (rc) {
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_GOT_NOTHING:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_PARTIAL_FILE:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
      return true;
    default:
      return false;
  }
}

bool SleepCancellableMs(int delay_ms, const std::function<bool()>& cancelled) {
  if (delay_ms <= 0) {
    return !(cancelled && cancelled());
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (cancelled && cancelled()) {
      return false;
    }
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    const int step = static_cast<int>(std::min<int64_t>(50, std::max<int64_t>(1, rem.count())));
    std::this_thread::sleep_for(std::chrono::milliseconds(step));
  }
  return !(cancelled && cancelled());
}

int ComputeBackoffMs(const RetryPolicy& policy, int retry_index, int retry_after_sec) {
  const int max_ms = std::max(0, policy.max_delay_ms);
  if (retry_after_sec >= 0) {
    const int ra_ms = std::min(retry_after_sec, 60) * 1000;
    return max_ms > 0 ? std::min(ra_ms, max_ms) : ra_ms;
  }
  const int base = std::max(0, policy.base_delay_ms);
  if (base == 0) {
    return 0;
  }
  const uint64_t shift = static_cast<uint64_t>(std::clamp(retry_index, 0, 20));
  uint64_t delay_u64 = static_cast<uint64_t>(base) << shift;
  if (max_ms > 0) {
    delay_u64 = std::min<uint64_t>(delay_u64, static_cast<uint64_t>(max_ms));
  }
  delay_u64 = std::min<uint64_t>(delay_u64, static_cast<uint64_t>(INT_MAX / 2));
  int delay = static_cast<int>(delay_u64);
  thread_local std::mt19937 rng{std::random_device{}()};
  const int jitter_span = std::max(1, delay / 5);
  std::uniform_int_distribution<int> dist(-jitter_span, jitter_span);
  delay = std::max(1, delay + dist(rng));
  if (max_ms > 0) {
    delay = std::min(delay, max_ms);
  }
  return delay;
}

struct StreamState {
  CURL* curl = nullptr;
  SseParser parser;
  const std::function<bool()>* cancelled = nullptr;
  bool status_checked = false;
  long http_code = 0;
  bool was_cancelled = false;
  bool stop_requested = false;
  std::string error_body;
  int retry_after_sec = -1;

  StreamState(CURL* c,
              SseParser::Callback cb,
              const std::function<bool()>* cancel_fn)
      : curl(c), parser(std::move(cb)), cancelled(cancel_fn) {}
};

size_t HeaderCallback(char* buffer, size_t size, size_t nitems, void* userdata) {
  const size_t total = size * nitems;
  auto* st = static_cast<StreamState*>(userdata);
  std::string_view line(buffer, total);
  if (util::StartsWithIgnoreCaseAscii(line, "retry-after:")) {
    line.remove_prefix(12);
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
      line.remove_prefix(1);
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' ||
                             line.back() == ' ' || line.back() == '\t')) {
      line.remove_suffix(1);
    }
    if (!line.empty()) {
      std::string s(line);
      char* end = nullptr;
      const long secs = std::strtol(s.c_str(), &end, 10);
      if (end == s.c_str() + s.size() && secs >= 0) {
        st->retry_after_sec = static_cast<int>(std::min<long>(secs, 60));
      }
    }
  }
  return total;
}

size_t WriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* st = static_cast<StreamState*>(userdata);
  const size_t total = size * nmemb;
  if (st->stop_requested || (st->cancelled && (*st->cancelled)())) {
    st->was_cancelled = (st->cancelled && (*st->cancelled)());
    return 0;
  }
  if (!st->status_checked) {
    curl_easy_getinfo(st->curl, CURLINFO_RESPONSE_CODE, &st->http_code);
    st->status_checked = true;
  }
  const std::string_view chunk(ptr, total);
  if (st->http_code >= 200 && st->http_code < 300) {
    st->parser.Feed(chunk);
  } else if (st->error_body.size() < kMaxErrorBodyBytes) {
    const size_t take =
        std::min(kMaxErrorBodyBytes - st->error_body.size(), chunk.size());
    st->error_body.append(chunk.data(), take);
  }
  if (st->cancelled && (*st->cancelled)()) {
    st->was_cancelled = true;
    return 0;
  }
  return total;
}

int ProgressCallback(void* clientp,
                     curl_off_t,
                     curl_off_t,
                     curl_off_t,
                     curl_off_t) {
  auto* st = static_cast<StreamState*>(clientp);
  if (st->cancelled && (*st->cancelled)()) {
    st->was_cancelled = true;
    return 1;
  }
  return 0;
}

}  // namespace

HttpResponse HttpPostSse(
    const HttpRequest& req,
    const std::function<bool()>& cancelled,
    const std::function<void(std::string_view event, std::string_view data)>&
        on_sse) {
  EnsureCurlGlobalInitialized();
  HttpResponse resp;
  if (cancelled && cancelled()) {
    resp.cancelled = true;
    return resp;
  }

  const int max_retries = std::max(0, req.retry.max_retries);
  for (int attempt = 0; attempt <= max_retries; ++attempt) {
    resp = HttpResponse{};
    resp.attempts = attempt + 1;
    if (cancelled && cancelled()) {
      resp.cancelled = true;
      return resp;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
      resp.transport_err = "curl_easy_init failed";
      return resp;
    }
    struct CurlGuard {
      CURL* c = nullptr;
      curl_slist* headers = nullptr;
      ~CurlGuard() {
        if (headers) curl_slist_free_all(headers);
        if (c) curl_easy_cleanup(c);
      }
    } guard{curl, nullptr};

    for (const auto& h : req.headers) {
      guard.headers = curl_slist_append(guard.headers, h.c_str());
    }
    // Disable curl's default "Expect: 100-continue" round-trip delay.
    guard.headers = curl_slist_append(guard.headers, "Expect:");

    size_t sse_events = 0;
    auto counting_sse = [&](std::string_view ev, std::string_view data) {
      ++sse_events;
      if (on_sse) {
        on_sse(ev, data);
      }
    };
    util::Log().debug("http: POST {} body_bytes={} attempt={}/{}", req.url,
                      req.body.size(), attempt + 1, max_retries + 1);
    StreamState state(curl, counting_sse, &cancelled);
    char errbuf[CURL_ERROR_SIZE] = {};
    curl_easy_setopt(curl, CURLOPT_URL, req.url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, guard.headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req.body.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                     static_cast<curl_off_t>(req.body.size()));
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, HeaderCallback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &state);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &state);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, ProgressCallback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &state);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, req.connect_timeout_sec);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT,
                     kStreamLowSpeedLimitBytesPerSec);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, kStreamLowSpeedTimeSec);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

    const CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    resp.status_code = static_cast<int>(code);
    resp.cancelled = state.was_cancelled || (cancelled && cancelled());
    resp.error_body = std::move(state.error_body);
    resp.retry_after_sec = state.retry_after_sec;
    if (!resp.cancelled && rc == CURLE_OK && code >= 200 && code < 300) {
      state.parser.Finish();
    } else if (!resp.cancelled && rc != CURLE_OK) {
      resp.transport_err =
          (errbuf[0] != '\0') ? std::string(errbuf)
                              : std::string(curl_easy_strerror(rc));
    }
    util::Log().debug(
        "http: POST {} done status={} sse_events={} cancelled={} attempts={} err='{}'",
        req.url, resp.status_code, sse_events, resp.cancelled, resp.attempts,
        resp.transport_err);

    const bool can_retry =
        !resp.cancelled && sse_events == 0 && attempt < max_retries &&
        ((rc != CURLE_OK && IsRetryableCurlCode(rc)) ||
         (rc == CURLE_OK && IsRetryableHttpStatus(resp.status_code)));
    if (!can_retry) {
      return resp;
    }
    const int delay_ms =
        ComputeBackoffMs(req.retry, attempt, resp.retry_after_sec);
    util::Log().warn(
        "http: retrying POST {} after {}ms (attempt {}/{}, status={}, err='{}')",
        req.url, delay_ms, attempt + 2, max_retries + 1, resp.status_code,
        resp.transport_err);
    if (!SleepCancellableMs(delay_ms, cancelled)) {
      resp.cancelled = true;
      return resp;
    }
  }
  return resp;
}

std::string ExtractHttpErrorMessage(const HttpResponse& resp) {
  if (!resp.transport_err.empty()) {
    return "network error: " + resp.transport_err;
  }
  std::string detail;
  if (!resp.error_body.empty()) {
    const auto parsed = nlohmann::json::parse(resp.error_body, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object()) {
      if (parsed.contains("error")) {
        const auto& err = parsed["error"];
        if (err.is_object() && err.contains("message") &&
            err["message"].is_string()) {
          detail = err["message"].get<std::string>();
        } else if (err.is_string()) {
          detail = err.get<std::string>();
        }
      } else if (parsed.contains("message") && parsed["message"].is_string()) {
        detail = parsed["message"].get<std::string>();
      }
    }
    if (detail.empty()) {
      detail = resp.error_body.substr(0, 300);
    }
  }
  while (!detail.empty() &&
         (detail.back() == '\n' || detail.back() == '\r' || detail.back() == ' ')) {
    detail.pop_back();
  }
  if (detail.empty()) {
    return "HTTP " + std::to_string(resp.status_code);
  }
  return "HTTP " + std::to_string(resp.status_code) + ": " + detail;
}

}  // namespace orgness::llm
