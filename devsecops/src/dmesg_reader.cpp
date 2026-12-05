#include "config.h"

#include "dmesg_reader.hpp"

#include "log_reader_helpers.hpp"

#include <liburing.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace opsd {

// ===========================================================================
// DmesgReader
// ===========================================================================

DmesgReader::~DmesgReader() { stop(); }

DmesgReader::DmesgReader(std::size_t recent_capacity,
                         std::size_t pending_capacity)
    : recent_capacity_{std::max<std::size_t>(1, recent_capacity)},
      pending_capacity_{std::max<std::size_t>(1, pending_capacity)},
      recent_{recent_capacity_}, recent_head_{0}, recent_count_{0},
      pending_{pending_capacity_} {}

void DmesgReader::start() {
  if (running_.exchange(true, std::memory_order_relaxed)) {
    return;
  }
  SPDLOG_DEBUG("starting /dev/kmsg reader");
  dmesg_thread_ = std::thread(&DmesgReader::run, this);
}

void DmesgReader::stop() {
  if (!running_.exchange(false, std::memory_order_relaxed)) {
    return;
  }
  if (dmesg_thread_.joinable()) {
    dmesg_thread_.join();
  }
}

DmesgReader::Backlog DmesgReader::backlog(std::size_t max_records) const {
  std::lock_guard<std::mutex> lock(mutex_);

  Backlog result;
  result.cutoff = next_sequence_;

  const std::size_t count =
      std::min({max_records, recent_count_, recent_capacity_});
  result.lines.reserve(count);
  const std::size_t start =
      (recent_head_ + recent_capacity_ - count) % recent_capacity_;
  for (std::size_t index = 0; index < count; ++index) {
    result.lines.push_back(recent_[(start + index) % recent_capacity_]);
  }
  return result;
}

void DmesgReader::push(LogPayload record, bool pending) {
  // /dev/kmsg supplies a kernel-global sequence number. Preserve it so a
  // reader reopen cannot replay retained records as new dashboard entries.
  record.source = LogSource::Dmesg;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (record.sequence < next_sequence_) {
      return;
    }
    next_sequence_ = record.sequence + 1;
    recent_[recent_head_] = record;
    recent_head_ = (recent_head_ + 1) % recent_capacity_;
    if (recent_count_ < recent_capacity_) {
      ++recent_count_;
    }
  }

  if (pending && !pending_.try_push(record)) {
    const auto dropped = pending_.dropped();
    // Avoid turning overload into a logging storm; report at powers of two.
    if ((dropped & (dropped - 1)) == 0) {
      SPDLOG_WARN("dmesg pending queue full; dropped newest record (total={})",
                  dropped);
    }
  }
}

/// Drain all currently available /dev/kmsg records. The initial drain seeds
/// the dashboard backlog; subsequent drains enqueue live records for broadcast.
bool DmesgReader::drain_kmsg(int fd, bool pending) {
  constexpr std::size_t kMaxRecordsPerDrain = 4096;
  std::array<char, 8192> buffer{};

  for (std::size_t count = 0; count < kMaxRecordsPerDrain; ++count) {
    const ssize_t received = ::read(fd, buffer.data(), buffer.size());
    if (received > 0) {
      LogPayload record;
      if (make_kmsg_record(std::string_view{buffer.data(),
                                            static_cast<std::size_t>(received)},
                           record)) {
        push(std::move(record), pending);
      }
      continue;
    }

    if (received == 0) {
      return false;
    }

    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return true;
    }
    if (errno == EPIPE) {
      // The kernel ring overran while this reader was behind. The next read
      // resumes at the oldest record that is still retained by the kernel.
      SPDLOG_DEBUG("/dev/kmsg overrun; resuming from retained kernel records");
      continue;
    }
    SPDLOG_DEBUG("/dev/kmsg read failed: {}", errno_text(errno));
    return false;
  }

  // A full batch means the device may still be readable. The level-triggered
  // poll will fire again after the next readiness request is armed.
  return true;
}

void DmesgReader::run() {
  struct io_uring ring{};
  const int ring_result = io_uring_queue_init(16, &ring, 0);
  if (ring_result < 0) {
    SPDLOG_ERROR("dmesg io_uring initialization failed: {}",
                 errno_text(-ring_result));
    return;
  }
  SPDLOG_DEBUG("dmesg io_uring ring initialized (depth 16)");

  bool seeded = false;
  bool ring_ready = true;
  int active_fd = -1;

  while (running_.load(std::memory_order_relaxed)) {
    active_fd = ::open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (active_fd < 0) {
      SPDLOG_DEBUG("cannot open /dev/kmsg: {}", errno_text(errno));
      sleep_while_running(running_, std::chrono::seconds(1));
      continue;
    }

    if (!seeded) {
      if (!drain_kmsg(active_fd, true)) {
        SPDLOG_DEBUG("initial /dev/kmsg read failed; reopening");
        ::close(active_fd);
        active_fd = -1;
        sleep_while_running(running_, std::chrono::seconds(1));
        continue;
      }
      seeded = true;
      SPDLOG_DEBUG("seeded {} recent kernel log line(s)", recent_count_);
    }

    bool reopen = false;
    bool poll_pending = false;
    while (running_.load(std::memory_order_relaxed) && !reopen) {
      if (!poll_pending) {
        auto *sqe = io_uring_get_sqe(&ring);
        if (sqe == nullptr) {
          SPDLOG_ERROR("dmesg io_uring submission queue is full");
          reopen = true;
          break;
        }
        io_uring_prep_poll_add(sqe, active_fd, POLLIN);
        io_uring_sqe_set_data64(sqe, 1);
        const int submitted = io_uring_submit(&ring);
        if (submitted < 0) {
          SPDLOG_DEBUG("dmesg poll submission failed: {}; reopening",
                       errno_text(-submitted));
          reopen = true;
          break;
        }
        poll_pending = true;
      }

      struct io_uring_cqe *cqe = nullptr;
      struct __kernel_timespec timeout{};
      timeout.tv_sec = 0;
      timeout.tv_nsec = 250000000L;
      const int waited = io_uring_wait_cqe_timeout(&ring, &cqe, &timeout);
      if (waited == -ETIME || waited == -EINTR) {
        continue; // Keep the one-shot readiness request in flight.
      }
      if (waited < 0) {
        SPDLOG_DEBUG("dmesg io_uring wait failed: {}; reopening",
                     errno_text(-waited));
        reopen = true;
        break;
      }

      const int poll_result = cqe->res;
      io_uring_cqe_seen(&ring, cqe);
      poll_pending = false;
      if (poll_result < 0) {
        if (poll_result != -ECANCELED) {
          SPDLOG_DEBUG("dmesg poll failed: {}; reopening",
                       errno_text(-poll_result));
          reopen = true;
        }
        break;
      }

      if (!drain_kmsg(active_fd, true)) {
        reopen = true;
      }
    }

    // A fatal wait/submission error may leave a poll request outstanding.
    // Recreate this reader's ring before closing the monitored descriptor.
    bool ring_failed = false;
    if (running_.load(std::memory_order_relaxed) && reopen) {
      io_uring_queue_exit(&ring);
      ring_ready = false;
      const int reset = io_uring_queue_init(16, &ring, 0);
      if (reset < 0) {
        SPDLOG_ERROR("cannot reinitialize dmesg io_uring ring: {}",
                     errno_text(-reset));
        ring_failed = true;
      } else {
        ring_ready = true;
      }
    }

    // On shutdown leave the descriptor open until queue_exit cancels any
    // outstanding readiness poll.
    if (running_.load(std::memory_order_relaxed)) {
      ::close(active_fd);
      active_fd = -1;
    }
    if (ring_failed) {
      break;
    }
    if (running_.load(std::memory_order_relaxed) && reopen) {
      sleep_while_running(running_, std::chrono::seconds(1));
    }
  }

  if (ring_ready) {
    io_uring_queue_exit(&ring);
  }
  if (active_fd >= 0) {
    ::close(active_fd);
  }
  SPDLOG_DEBUG("dmesg reader stopped");
}

// ===========================================================================
} // namespace opsd
