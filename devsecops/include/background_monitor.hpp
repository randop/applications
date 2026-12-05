#pragma once

#include "sysmon.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>

namespace sysmon {

/// Latest snapshot published by the background thread.
struct Metrics {
  double cpu_percent{0.0};
  double mem_percent{0.0};
  double mem_used_mib{0.0};
  double mem_total_mib{0.0};
  std::optional<double> temp_celsius;
  std::chrono::steady_clock::time_point timestamp{};
};

/// Background sampler. Start once, stop on destruction (or explicit stop()).
///
/// The published Metrics are handed off through a seqlock, so get() is a
/// wait-free, lock-free read that never contends with the sampling thread or
/// costs a mutex acquisition on the render path.
class BackgroundMonitor {
public:
  explicit BackgroundMonitor(
      std::chrono::milliseconds interval = std::chrono::milliseconds{1000})
      : interval_(interval) {
    // Take the first CPU sample before the thread starts so the first
    // published value is already a real delta.
    if (auto snap = mon_.read_cpu(false)) {
      prev_ = std::move(*snap);
    }
    worker_ = std::thread([this] { run(); });
  }

  ~BackgroundMonitor() { stop(); }

  BackgroundMonitor(const BackgroundMonitor &) = delete;
  BackgroundMonitor &operator=(const BackgroundMonitor &) = delete;

  BackgroundMonitor(BackgroundMonitor &&) = delete;
  BackgroundMonitor &operator=(BackgroundMonitor &&) = delete;

  void stop() noexcept {
    if (running_.exchange(false)) {
      {
        std::lock_guard lock(wake_mutex_);
      }
      wake_cv_.notify_all();
      if (worker_.joinable()) {
        worker_.join();
      }
    }
  }

  /// Wait-free, lock-free copy of the most recent metrics.
  [[nodiscard]] Metrics get() const noexcept {
    for (int attempt = 0; attempt < 64; ++attempt) {
      const auto s1 = seq_.load(std::memory_order_acquire);
      Metrics result = latest_;
      const auto s2 = seq_.load(std::memory_order_acquire);
      if (s1 == s2) {
        return result;
      }
    }
    return latest_;
  }

private:
  void publish(const Metrics &m) noexcept {
    auto s = seq_.load(std::memory_order_relaxed);
    seq_.store(s + 1, std::memory_order_release); // odd = writing
    latest_ = m;
    seq_.store(s + 2, std::memory_order_release); // even = done
  }

  void run() {
    while (running_.load(std::memory_order_relaxed)) {
      // Interruptible sleep so stop() returns immediately.
      {
        std::unique_lock lock(wake_mutex_);
        wake_cv_.wait_for(lock, interval_, [this] {
          return !running_.load(std::memory_order_relaxed);
        });
      }
      if (!running_.load(std::memory_order_relaxed)) {
        break;
      }

      Metrics m;
      m.timestamp = std::chrono::steady_clock::now();

      // CPU (delta against previous sample)
      if (auto curr = mon_.read_cpu(false)) {
        if (auto pct = Monitor::cpu_usage_percent(prev_, *curr)) {
          m.cpu_percent = *pct;
        }
        prev_ = std::move(*curr);
      }

      // Memory
      if (auto mem = mon_.read_memory()) {
        m.mem_percent = mem->usage_percent();
        m.mem_used_mib = mem->used_kib() / 1024.0;
        m.mem_total_mib = mem->total_kib / 1024.0;
      }

      // Temperature
      m.temp_celsius = mon_.cpu_temperature_celsius();

      publish(m);
    }
  }

  Monitor mon_;
  CpuSnapshot prev_{};
  mutable std::atomic<std::uint64_t> seq_{0};
  mutable Metrics latest_{};
  std::chrono::milliseconds interval_;
  std::atomic<bool> running_{true};
  std::mutex wake_mutex_;
  std::condition_variable wake_cv_;
  std::thread worker_;
};

} // namespace sysmon