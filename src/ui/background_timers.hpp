#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

namespace orgness::ui {

// PIMPL owner of the two background UI timers (event-driven schedule wakeup +
// phase-accurate 1 Hz software caret blink), built on C++23 std::jthread +
// std::stop_token + std::condition_variable_any.
class BackgroundTimers {
 public:
  struct Callbacks {
    std::function<void()> on_wakeup;
  };

  struct Config {
    std::chrono::milliseconds blink_half_period{500};
    std::chrono::seconds max_scheduler_sleep{30};
    std::chrono::milliseconds deferred_poke_interval{1000};
  };

  explicit BackgroundTimers(Callbacks callbacks);
  BackgroundTimers(Callbacks callbacks, Config config);
  ~BackgroundTimers();

  BackgroundTimers(const BackgroundTimers&) = delete;
  BackgroundTimers& operator=(const BackgroundTimers&) = delete;
  BackgroundTimers(BackgroundTimers&&) noexcept;
  BackgroundTimers& operator=(BackgroundTimers&&) noexcept;

  // Arms or clears the next scheduled node wakeup time (sleeps idle when nullopt).
  void SetNextScheduledWakeup(
      std::optional<std::chrono::system_clock::time_point> next_wakeup);

  // Enables/disables caret blinking and optionally resets blink phase to visible.
  void SetCaretBlinkActive(bool active, bool reset_phase = true);

  // Returns whether the software caret is currently in the visible half-period.
  [[nodiscard]] bool CaretVisible() const noexcept;

  // Explicitly stops both jthreads early (also guaranteed by destructor).
  void Stop();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace orgness::ui
