#pragma once

#include "config.hpp"
#include "opsd_ipc.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include <liburing.h>

namespace opsd {

/// Lock-free probe status consumer with io_uring backend.
///
/// A dedicated background thread owns the io_uring ring and performs all I/O.
/// The UI thread calls latest() — a wait-free seqlock read — to obtain a
/// consistent snapshot without ever blocking on a syscall or mutex.
class Client {
public:
  /// Number of log lines kept for the dashboard log pane (default: 60).
  static constexpr std::size_t kDefaultLogHistory = 60;

  struct LogLine {
    std::array<char, kLogLineCapacity> text{};
  };

  struct LogSnapshot {
    std::vector<LogLine> lines{};
    std::size_t count{0};
  };

  explicit Client(std::size_t log_history = kDefaultLogHistory);
  ~Client();

  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  Client(Client &&) = delete;
  Client &operator=(Client &&) = delete;

  /// No-op kept for API compatibility; the background thread handles I/O.
  void update() noexcept {}

  /// Wait-free, lock-free snapshot read.  Returns a consistent ProbeStatus
  /// from the most recent completed frame, or the initial all-BAD state.
  [[nodiscard]] ProbeStatus latest() const noexcept;

  /// Copy the most recent log lines into @p snapshot, oldest first.
  /// Only the last @p max_lines lines are copied (capped at @c log_history_).
  /// If @p max_lines is 0, copies all @c log_count_ lines (legacy behaviour).
  void log_snapshot(LogSnapshot &snapshot, std::size_t max_lines) const;

  [[nodiscard]] bool connected() const noexcept {
    return connected_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] std::size_t log_history() const noexcept {
    return log_history_;
  }

  /// Monotonically increasing generation for the displayed log history.
  /// Lets the render loop avoid copying the snapshot when no log changed.
  [[nodiscard]] std::uint64_t log_generation() const noexcept {
    return log_generation_.load(std::memory_order_relaxed);
  }

private:
  /// Owns the io_uring ring. Returns false on a fatal ring error.
  [[nodiscard]] bool run_uring();
  /// Receives status/log frames on @p fd until disconnect.  Returns false on
  /// a fatal io_uring error, true on EOF/connection loss or shutdown.
  [[nodiscard]] bool receive_frames(int fd);
  void run();
  void handle_message(const Message &message, ssize_t received);
  void publish(const ProbeStatus &status) noexcept;
  void publish_log(const LogPayload &log) noexcept;
  void reset_logs() noexcept;
  void fallback_poll();

  std::atomic<bool> running_{true};
  std::atomic<bool> connected_{false};

  // Seqlock: even = stable, odd = write in progress.
  // On x86_64 uint64_t is lock-free; ProbeStatus memcpy is <1ns.
  mutable std::atomic<std::uint64_t> seq_{0};
  mutable ProbeStatus data_{};

  // Log lines are lower-frequency than status frames; a short mutex keeps the
  // copy simple while the UI only reads it once per rendered frame.
  mutable std::mutex log_mutex_;
  const std::size_t log_history_;
  std::vector<LogLine> log_lines_;
  std::size_t log_head_{0};
  std::size_t log_count_{0};
  // Journal and dmesg sequence numbers are independent and must be tracked
  // separately to avoid discarding valid records from the other source.
  std::array<std::uint64_t, opsd::kLogSourceCount> last_log_sequences_{};
  std::array<bool, opsd::kLogSourceCount> have_log_sequences_{};
  std::atomic<std::uint64_t> log_generation_{0};

  // io_uring state.  The ring is created before the thread starts and is
  // destroyed by run() once the thread has finished using it.
  bool ring_ready_{false};
  struct io_uring ring_{};
  // Stable receive buffer for the single outstanding IORING_OP_RECV.
  Message incoming_{};

  // Declared last so all state is constructed before the thread starts.
  std::thread thread_;
};

} // namespace opsd