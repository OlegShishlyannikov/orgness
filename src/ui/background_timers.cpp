#include "ui/background_timers.hpp"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

namespace orgness::ui {

struct BackgroundTimers::Impl {
  Callbacks callbacks;
  Config config;

  std::mutex sched_mu;
  std::condition_variable_any sched_cv;
  bool sched_dirty = false;
  bool sched_notified = false;
  std::optional<std::chrono::system_clock::time_point> sched_next_wakeup;

  mutable std::mutex blink_mu;
  std::condition_variable_any blink_cv;
  bool blink_active = false;
  uint64_t blink_epoch_gen = 0;
  std::chrono::steady_clock::time_point blink_epoch =
      std::chrono::steady_clock::now();

  std::jthread scheduler_thread;
  std::jthread blink_thread;

  Impl(Callbacks cbs, Config cfg) : callbacks(std::move(cbs)), config(cfg) {
    scheduler_thread = std::jthread([this](std::stop_token st) {
      std::unique_lock<std::mutex> lock(sched_mu);
      while (!st.stop_requested()) {
        sched_dirty = false;
        if (!sched_next_wakeup.has_value()) {
          sched_cv.wait(lock, st, [&] { return sched_dirty; });
          continue;
        }
        if (sched_notified) {
          const bool interrupted = sched_cv.wait_for(
              lock, st, config.deferred_poke_interval,
              [&] { return sched_dirty; });
          if (st.stop_requested() || interrupted) {
            continue;
          }
          lock.unlock();
          if (callbacks.on_wakeup) callbacks.on_wakeup();
          lock.lock();
          continue;
        }
        const auto now = std::chrono::system_clock::now();
        const auto target = *sched_next_wakeup;
        const auto wake = std::min(target, now + config.max_scheduler_sleep);
        if (wake > now) {
          const bool interrupted =
              sched_cv.wait_until(lock, st, wake, [&] { return sched_dirty; });
          if (st.stop_requested() || interrupted) {
            continue;
          }
        }
        const auto after = std::chrono::system_clock::now();
        if (after < wake) {
          continue;
        }
        if (after >= target) {
          sched_notified = true;
        }
        lock.unlock();
        if (callbacks.on_wakeup) callbacks.on_wakeup();
        lock.lock();
      }
    });

    if (config.blink_half_period.count() > 0) {
      blink_thread = std::jthread([this](std::stop_token st) {
        std::unique_lock<std::mutex> lock(blink_mu);
        while (!st.stop_requested()) {
          if (!blink_active) {
            blink_cv.wait(lock, st, [&] { return blink_active; });
            continue;
          }
          const uint64_t gen = blink_epoch_gen;
          const auto now = std::chrono::steady_clock::now();
          const auto elapsed =
              std::max(std::chrono::steady_clock::duration::zero(),
                       now - blink_epoch);
          const auto next_half = (elapsed / config.blink_half_period) + 1;
          const auto deadline = blink_epoch + next_half * config.blink_half_period;
          const bool woke_early = blink_cv.wait_until(
              lock, st, deadline,
              [&] { return !blink_active || blink_epoch_gen != gen; });
          if (st.stop_requested() || woke_early || !blink_active) {
            continue;
          }
          lock.unlock();
          if (callbacks.on_wakeup) callbacks.on_wakeup();
          lock.lock();
        }
      });
    }
  }

  void Stop() {
    if (scheduler_thread.joinable()) {
      scheduler_thread.request_stop();
      sched_cv.notify_all();
      scheduler_thread.join();
    }
    if (blink_thread.joinable()) {
      blink_thread.request_stop();
      blink_cv.notify_all();
      blink_thread.join();
    }
  }
};

BackgroundTimers::BackgroundTimers(Callbacks callbacks)
    : BackgroundTimers(std::move(callbacks), Config{}) {}

BackgroundTimers::BackgroundTimers(Callbacks callbacks, Config config)
    : impl_(std::make_unique<Impl>(std::move(callbacks), config)) {}

BackgroundTimers::~BackgroundTimers() = default;
BackgroundTimers::BackgroundTimers(BackgroundTimers&&) noexcept = default;
BackgroundTimers& BackgroundTimers::operator=(BackgroundTimers&&) noexcept =
    default;

void BackgroundTimers::SetNextScheduledWakeup(
    std::optional<std::chrono::system_clock::time_point> next_wakeup) {
  if (!impl_) {
    return;
  }
  {
    const std::lock_guard<std::mutex> lock(impl_->sched_mu);
    impl_->sched_next_wakeup = next_wakeup;
    impl_->sched_dirty = true;
    impl_->sched_notified = false;
  }
  impl_->sched_cv.notify_one();
}

void BackgroundTimers::SetCaretBlinkActive(bool active, bool reset_phase) {
  if (!impl_) {
    return;
  }
  bool notify = false;
  {
    const std::lock_guard<std::mutex> lock(impl_->blink_mu);
    if (impl_->blink_active != active) {
      impl_->blink_active = active;
      if (active) {
        impl_->blink_epoch = std::chrono::steady_clock::now();
        ++impl_->blink_epoch_gen;
      }
      notify = true;
    } else if (active && reset_phase) {
      impl_->blink_epoch = std::chrono::steady_clock::now();
      ++impl_->blink_epoch_gen;
      notify = true;
    }
  }
  if (notify) {
    impl_->blink_cv.notify_one();
  }
}

bool BackgroundTimers::CaretVisible() const noexcept {
  if (!impl_ || impl_->config.blink_half_period.count() <= 0) {
    return true;
  }
  const std::lock_guard<std::mutex> lock(impl_->blink_mu);
  if (!impl_->blink_active) {
    return true;
  }
  const auto elapsed =
      std::max(std::chrono::steady_clock::duration::zero(),
               std::chrono::steady_clock::now() - impl_->blink_epoch);
  return ((elapsed / impl_->config.blink_half_period) % 2) == 0;
}

void BackgroundTimers::Stop() {
  if (impl_) {
    impl_->Stop();
  }
}

}  // namespace orgness::ui
