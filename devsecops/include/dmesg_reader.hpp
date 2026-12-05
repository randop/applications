#pragma once

#include "config.hpp"
#include "log_reader.hpp"
#include "spsc_ring.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include <mutex>
#include <thread>
#include <vector>

namespace opsd {

/// Follows the kernel ring buffer through /dev/kmsg and makes new lines
/// available to the server for broadcast. Its dedicated io_uring instance
/// monitors /dev/kmsg readiness without a subprocess or blocking stdio.
class DmesgReader final : public LogReaderInterface {
public:
  /// Number of lines retained for a newly connected dashboard (default: 25).
  static constexpr std::size_t kDefaultRecentCapacity = 25;
  /// Maximum number of not-yet-broadcast lines buffered in memory (default:
  /// 512).
  static constexpr std::size_t kDefaultPendingCapacity = 512;

  DmesgReader()
      : DmesgReader(kDefaultRecentCapacity, kDefaultPendingCapacity) {}
  explicit DmesgReader(std::size_t recent_capacity = kDefaultRecentCapacity,
                       std::size_t pending_capacity = kDefaultPendingCapacity);
  ~DmesgReader() override;

  DmesgReader(const DmesgReader &) = delete;
  DmesgReader &operator=(const DmesgReader &) = delete;

  DmesgReader(DmesgReader &&) = delete;
  DmesgReader &operator=(DmesgReader &&) = delete;

  // LogReaderInterface implementation
  void start() override;
  void stop() override;

  [[nodiscard]] std::size_t recent_capacity() const noexcept override {
    return recent_capacity_;
  }

  [[nodiscard]] std::size_t pending_capacity() const noexcept override {
    return pending_capacity_;
  }

  [[nodiscard]] LogSource source() const noexcept override {
    return LogSource::Dmesg;
  }

  [[nodiscard]] bool try_pop_pending(LogPayload &record) noexcept override {
    return pending_.try_pop(record);
  }

  [[nodiscard]] Backlog backlog(std::size_t max_records) const override;

private:
  void run();
  [[nodiscard]] bool drain_kmsg(int fd, bool pending);
  void push(LogPayload record, bool pending);

  std::size_t recent_capacity_{25};
  std::size_t pending_capacity_{512};
  mutable std::mutex mutex_;
  std::vector<LogPayload> recent_;
  std::size_t recent_head_{0};
  std::size_t recent_count_{0};
  SpscRing<LogPayload> pending_;
  std::uint64_t next_sequence_{0};

  std::atomic<bool> running_{false};
  std::thread dmesg_thread_;
};

} // namespace opsd
