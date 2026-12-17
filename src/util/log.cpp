#include "util/log.hpp"

#include "util/text.hpp"

#include <spdlog/sinks/base_sink.h>
#include <spdlog/sinks/null_sink.h>
#include <spdlog/sinks/systemd_sink.h>
#include <spdlog/spdlog.h>

#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>

namespace orgness::util {

namespace {

// Thread-safe delegating sink so the single immortal logger returned by Log()
// is never replaced or destroyed (preventing UAF across concurrent callers).
class SwappableSink final : public spdlog::sinks::base_sink<std::mutex> {
 public:
  explicit SwappableSink(spdlog::sink_ptr inner) : inner_(std::move(inner)) {}

  void SetInner(spdlog::sink_ptr inner) {
    const std::lock_guard<std::mutex> lock(mutex_);
    inner_ = std::move(inner);
  }

 protected:
  void sink_it_(const spdlog::details::log_msg& msg) override {
    if (inner_) {
      inner_->log(msg);
    }
  }

  void flush_() override {
    if (inner_) {
      inner_->flush();
    }
  }

 private:
  spdlog::sink_ptr inner_;
};

struct LoggerState {
  std::shared_ptr<SwappableSink> sink;
  std::shared_ptr<spdlog::logger> logger;

  LoggerState() {
    sink = std::make_shared<SwappableSink>(
        std::make_shared<spdlog::sinks::null_sink_mt>());
    logger = std::make_shared<spdlog::logger>("orgness", sink);
    logger->set_level(spdlog::level::off);
  }
};

LoggerState& GetLoggerState() {
  // Immortal heap-allocated state avoids static destruction order fiascos
  // and guarantees references returned by Log() stay valid for process life.
  static auto* state = new LoggerState();
  return *state;
}

spdlog::level::level_enum ResolveEnvLevel() {
  const char* raw = std::getenv("ORGNESS_LOG");
  if (!raw || raw[0] == '\0') {
    return spdlog::level::debug;
  }
  const std::string low = ToLowerAscii(TrimAllWs(raw));
  if (low == "trace") return spdlog::level::trace;
  if (low == "debug") return spdlog::level::debug;
  if (low == "info") return spdlog::level::info;
  if (low == "warn" || low == "warning") return spdlog::level::warn;
  if (low == "err" || low == "error") return spdlog::level::err;
  if (low == "critical") return spdlog::level::critical;
  if (low == "off") return spdlog::level::off;
  return spdlog::level::debug;
}

}  // namespace

void InitLogging() {
  auto& st = GetLoggerState();
  auto sd_sink = std::make_shared<spdlog::sinks::systemd_sink_mt>(
      "orgness", /*enable_formatting=*/false);
  st.sink->SetInner(std::move(sd_sink));
  const auto lvl = ResolveEnvLevel();
  st.logger->set_level(lvl);
  st.logger->flush_on(spdlog::level::debug);
  spdlog::set_default_logger(st.logger);
}

spdlog::logger& Log() { return *GetLoggerState().logger; }

}  // namespace orgness::util
