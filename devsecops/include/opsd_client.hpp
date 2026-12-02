#pragma once

#include "opsd_service.hpp"

#include <atomic>
#include <thread>

#include <liburing.h>

namespace opsd {

/// Lock-free probe status consumer with io_uring backend.
///
/// A dedicated background thread owns the io_uring ring and performs all I/O.
/// The UI thread calls latest() — a wait-free seqlock read — to obtain a
/// consistent snapshot without ever blocking on a syscall or mutex.
class Client {
public:
  Client();
  ~Client();

  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  /// No-op kept for API compatibility; the background thread handles I/O.
  void update() noexcept {}

  /// Wait-free, lock-free snapshot read.  Returns a consistent ProbeStatus
  /// from the most recent completed frame, or the initial all-BAD state.
  [[nodiscard]] ProbeStatus latest() const noexcept;

  [[nodiscard]] bool connected() const noexcept {
    return connected_.load(std::memory_order_relaxed);
  }

private:
  void run();
  void publish(const ProbeStatus &status) noexcept;
  void fallback_poll();

  std::atomic<bool> running_{true};
  std::atomic<bool> connected_{false};

  // Seqlock: even = stable, odd = write in progress.
  // On x86_64 uint64_t is lock-free; 26-byte ProbeStatus memcpy is <1ns.
  mutable std::atomic<std::uint64_t> seq_{0};
  mutable ProbeStatus data_{};

  // io_uring state
  struct io_uring ring_;
  ProbeStatus incoming_{};
  struct io_uring_cqe *cqe_{nullptr};

  // Declared last so all state is constructed before the thread starts.
  std::thread thread_;
};

} // namespace opsd