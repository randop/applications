#pragma once

#include "opsd_service.hpp"

#include <atomic>
#include <cstdint>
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
  /// Owns the io_uring ring. Returns false on a fatal ring error.
  [[nodiscard]] bool run_uring();
  /// Receives ProbeStatus frames on @p fd until disconnect.  Returns false on
  /// a fatal io_uring error, true on EOF/connection loss or shutdown.
  [[nodiscard]] bool receive_frames(int fd);
  void run();
  void publish(const ProbeStatus &status) noexcept;
  void fallback_poll();

  std::atomic<bool> running_{true};
  std::atomic<bool> connected_{false};

  // Seqlock: even = stable, odd = write in progress.
  // On x86_64 uint64_t is lock-free; ProbeStatus memcpy is <1ns.
  mutable std::atomic<std::uint64_t> seq_{0};
  mutable ProbeStatus data_{};

  // io_uring state.  The ring is created before the thread starts and is
  // destroyed by run() once the thread has finished using it.
  bool ring_ready_{false};
  struct io_uring ring_{};
  // Stable receive buffer for the single outstanding IORING_OP_RECV.
  ProbeStatus incoming_{};

  // Declared last so all state is constructed before the thread starts.
  std::thread thread_;
};

} // namespace opsd