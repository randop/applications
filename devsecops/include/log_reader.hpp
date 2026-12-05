#pragma once

#include "opsd_ipc.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

namespace opsd {

/// Abstract interface for a log source reader.
///
/// A log reader runs in its own thread(s), follows a log source,
/// and makes new log lines available to the server for broadcast.
/// The server pulls pending lines one at a time via try_pop_pending() and
/// provides initial backlog to new clients via backlog().
///
/// Implementations must be safe for concurrent try_pop_pending() and
/// backlog() calls from the server thread while the reader's
/// internal thread(s) are pushing new lines.
class LogReaderInterface {
public:
  virtual ~LogReaderInterface() = default;

  /// Number of recent lines retained for new client backlog.
  virtual std::size_t recent_capacity() const noexcept = 0;

  /// Maximum number of not-yet-broadcast lines buffered internally.
  virtual std::size_t pending_capacity() const noexcept = 0;

  /// Source identifier used for per-source sequence and backlog tracking.
  virtual LogSource source() const noexcept = 0;

  /// Start the reader's background thread(s).
  virtual void start() = 0;

  /// Stop the reader's background thread(s) and wait for them.
  virtual void stop() = 0;

  /// Pop one pending line, oldest first. Returns false when the queue is empty.
  /// This avoids temporary vectors and heap allocation in the dispatch loop.
  [[nodiscard]] virtual bool try_pop_pending(LogPayload &record) noexcept = 0;

  /// Copy the most recent lines (oldest first) and the sequence cutoff that
  /// separates this snapshot from subsequent live lines.
  ///
  /// Called when a new client connects to provide immediate history.
  struct Backlog {
    std::vector<LogPayload> lines;
    /// Exclusive sequence cutoff: live lines with a lower sequence are already
    /// represented by (or older than) this snapshot.
    std::uint64_t cutoff{0};
  };
  [[nodiscard]] virtual Backlog backlog(std::size_t max_records) const = 0;

protected:
  LogReaderInterface() = default;
  LogReaderInterface(const LogReaderInterface &) = delete;
  LogReaderInterface &operator=(const LogReaderInterface &) = delete;

  LogReaderInterface(LogReaderInterface &&) = delete;
  LogReaderInterface &operator=(LogReaderInterface &&) = delete;
};

/// Manager for multiple log readers.
///
/// The server can own multiple log readers (journal, dmesg, etc.) and
/// poll each for new lines.  Distributes budget fairly across readers.
class LogReaderManager {
public:
  /// Add a log reader. The manager does not take ownership.
  void add(LogReaderInterface *reader) { readers_.push_back(reader); }

  /// Remove a log reader (no-op if not found).
  void remove(LogReaderInterface *reader) {
    readers_.erase(std::remove(readers_.begin(), readers_.end(), reader),
                   readers_.end());
  }

  /// Get combined backlog from all readers.
  [[nodiscard]] std::vector<LogReaderInterface::Backlog>
  backlog_all(std::size_t max_per_reader) const {
    std::vector<LogReaderInterface::Backlog> result;
    result.reserve(readers_.size());
    for (auto *reader : readers_) {
      result.push_back(reader->backlog(max_per_reader));
    }
    return result;
  }

  /// Start all readers.
  void start_all() {
    for (auto *reader : readers_) {
      reader->start();
    }
  }

  /// Stop all readers.
  void stop_all() {
    for (auto *reader : readers_) {
      reader->stop();
    }
  }

private:
  std::vector<LogReaderInterface *> readers_;
};

} // namespace opsd