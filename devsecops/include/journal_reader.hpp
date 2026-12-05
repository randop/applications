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

/// Follows the systemd journal and makes new lines available to the dashboard.
///
/// opsd runs as root, so it can read the same journal entries the old
/// `journalctl -ef` helper showed.  A small recent-history ring lets a
/// dashboard that connects later fill its log pane immediately.
class JournalReader final : public LogReaderInterface {
public:
  /// Number of lines retained for a newly connected dashboard (default: 25).
  static constexpr std::size_t kDefaultRecentCapacity = 25;
  /// Maximum number of not-yet-broadcast lines buffered in memory (default:
  /// 512).
  static constexpr std::size_t kDefaultPendingCapacity = 512;

  explicit JournalReader(
      std::size_t recent_capacity = kDefaultRecentCapacity,
      std::size_t pending_capacity = kDefaultPendingCapacity);
  ~JournalReader() override;

  JournalReader(const JournalReader &) = delete;
  JournalReader &operator=(const JournalReader &) = delete;

  JournalReader(JournalReader &&) = delete;
  JournalReader &operator=(JournalReader &&) = delete;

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
    return LogSource::Journal;
  }

  [[nodiscard]] bool try_pop_pending(LogPayload &record) noexcept override {
    return pending_.try_pop(record);
  }

  [[nodiscard]] Backlog backlog(std::size_t max_records) const override;

private:
  void run();
  void seed(const std::vector<LogPayload> &records);
  void push(LogPayload record, bool pending);

  mutable std::mutex mutex_;
  const std::size_t recent_capacity_;
  const std::size_t pending_capacity_;
  std::vector<LogPayload> recent_;
  std::size_t recent_head_{0};
  std::size_t recent_count_{0};
  SpscRing<LogPayload> pending_;
  std::uint64_t next_sequence_{0};

  std::atomic<bool> running_{false};
  std::thread thread_;
};

} // namespace opsd
