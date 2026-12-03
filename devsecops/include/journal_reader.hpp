#pragma once

#include "opsd_ipc.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace opsd {

/// Follows the systemd journal and makes new lines available to the dashboard.
///
/// opsd runs as root, so it can read the same journal entries the old
/// `journalctl -ef` helper showed.  A small recent-history ring lets a
/// dashboard that connects later fill its log pane immediately.
class JournalReader {
public:
  /// Number of lines retained for a newly connected dashboard.
  static constexpr std::size_t kRecentCapacity = 50;
  /// Maximum number of not-yet-broadcast lines buffered in memory.
  static constexpr std::size_t kPendingCapacity = 512;

  struct Backlog {
    std::vector<LogPayload> lines;
    /// Exclusive sequence cutoff: live lines with a lower sequence are already
    /// represented by (or older than) this snapshot.
    std::uint64_t cutoff{0};
  };

  JournalReader() = default;
  ~JournalReader();

  JournalReader(const JournalReader &) = delete;
  JournalReader &operator=(const JournalReader &) = delete;

  void start();
  void stop();

  /// Remove and return up to @p max_records pending lines, oldest first.
  [[nodiscard]] std::vector<LogPayload> take_pending(std::size_t max_records);

  /// Copy the most recent lines (oldest first) and the sequence cutoff that
  /// separates this snapshot from subsequent live lines.
  [[nodiscard]] Backlog backlog(std::size_t max_records) const;

private:
  void run();
  void run_dmesg();
  void seed(const std::vector<LogPayload> &records);
  void push(LogPayload record, bool pending);

  mutable std::mutex mutex_;
  std::array<LogPayload, kRecentCapacity> recent_{};
  std::size_t recent_head_{0};
  std::size_t recent_count_{0};
  std::deque<LogPayload> pending_;
  std::uint64_t next_sequence_{0};

  std::atomic<bool> running_{false};
  std::thread thread_;
  std::atomic<bool> dmesg_running_{false};
  std::thread dmesg_thread_;
};

} // namespace opsd