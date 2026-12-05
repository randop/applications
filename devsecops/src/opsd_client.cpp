#include "config.h"

#include "opsd_client.hpp"

#include "opsd_ipc.hpp"

#include <liburing.h>
#include <spdlog/spdlog.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <string>
#include <system_error>
#include <thread>

namespace opsd {
namespace {

[[nodiscard]] std::string errno_text(int error) {
  return std::error_code{error, std::generic_category()}.message();
}

/// Sleep for @p total in short slices so shutdown does not have to wait for
/// the entire backoff interval.
[[nodiscard]] bool sleep_while_running(const std::atomic<bool> &running,
                                       std::chrono::milliseconds total) {
  const auto deadline = std::chrono::steady_clock::now() + total;
  while (running.load(std::memory_order_relaxed)) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return true;
    }
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    std::this_thread::sleep_for(
        std::chrono::milliseconds{remaining < 50 ? remaining : 50});
  }
  return false;
}

} // namespace

Client::Client(std::size_t log_history)
    : log_history_(log_history), log_lines_(log_history) {
  SPDLOG_DEBUG("creating opsd client");
  const int result = io_uring_queue_init(16, &ring_, 0);
  if (result < 0) {
    SPDLOG_WARN("io_uring queue init failed ({}); client will use poll "
                "fallback",
                -result);
    ring_ready_ = false;
  } else {
    ring_ready_ = true;
    SPDLOG_DEBUG("io_uring ring initialized (depth 16)");
  }

  SPDLOG_DEBUG("starting opsd client thread");
  thread_ = std::thread(&Client::run, this);
}

Client::~Client() {
  SPDLOG_DEBUG("stopping opsd client");
  running_.store(false, std::memory_order_relaxed);
  if (thread_.joinable()) {
    thread_.join();
  }
  SPDLOG_DEBUG("opsd client stopped");
}

ProbeStatus Client::latest() const noexcept {
  for (int attempt = 0; attempt < 64; ++attempt) {
    const auto seq1 = seq_.load(std::memory_order_acquire);
    ProbeStatus result = data_;
    const auto seq2 = seq_.load(std::memory_order_acquire);
    if (seq1 == seq2) {
      return result; // Stable snapshot, consistent read
    }
  }
  return data_;
}

void Client::publish(const ProbeStatus &status) noexcept {
  auto s = seq_.load(std::memory_order_relaxed);
  seq_.store(s + 1, std::memory_order_release); // odd = writing
  data_ = status;
  seq_.store(s + 2, std::memory_order_release); // even = done
}

void Client::log_snapshot(LogSnapshot &snapshot, std::size_t max_lines) const {
  std::lock_guard<std::mutex> lock(log_mutex_);

  const std::size_t total = log_count_;
  const std::size_t copy_count =
      max_lines == 0 ? total : std::min(total, max_lines);
  const std::size_t start =
      (log_head_ + log_history_ - copy_count) % log_history_;

  snapshot.count = copy_count;
  snapshot.lines.resize(copy_count);
  for (std::size_t index = 0; index < copy_count; ++index) {
    snapshot.lines[index] = log_lines_[(start + index) % log_history_];
  }
}

void Client::publish_log(const LogPayload &log) noexcept {
  std::lock_guard<std::mutex> lock(log_mutex_);

  const auto source = static_cast<std::size_t>(log.source);
  if (source >= last_log_sequences_.size()) {
    SPDLOG_WARN("ignoring log line with unknown source {}",
                static_cast<std::uint32_t>(log.source));
    return;
  }
  if (have_log_sequences_[source] &&
      log.sequence <= last_log_sequences_[source]) {
    return; // Duplicate or out-of-order line from this source.
  }

  log_lines_[log_head_].text = log.text;
  log_lines_[log_head_].text[kLogLineCapacity - 1] = '\0';
  log_head_ = (log_head_ + 1) % log_history_;
  if (log_count_ < log_history_) {
    ++log_count_;
  }
  last_log_sequences_[source] = log.sequence;
  have_log_sequences_[source] = true;
  log_generation_.fetch_add(1, std::memory_order_relaxed);
}

void Client::reset_logs() noexcept {
  std::lock_guard<std::mutex> lock(log_mutex_);
  log_head_ = 0;
  log_count_ = 0;
  last_log_sequences_.fill(0);
  have_log_sequences_.fill(false);
  log_generation_.fetch_add(1, std::memory_order_relaxed);
}

void Client::handle_message(const Message &message, ssize_t received) {
  if (received < static_cast<ssize_t>(sizeof(MessageHeader))) {
    SPDLOG_WARN("short message header: {} bytes", received);
    return;
  }

  const auto length = static_cast<std::size_t>(received);
  if (message.header.length > sizeof(message.payload) ||
      length != sizeof(MessageHeader) + message.header.length) {
    SPDLOG_WARN("malformed message: type={} length={} received={}",
                static_cast<std::uint32_t>(message.header.type),
                message.header.length, received);
    return;
  }

  switch (message.header.type) {
  case MessageType::Status: {
    if (message.header.length != sizeof(ProbeStatus)) {
      SPDLOG_WARN("invalid status payload length: {}", message.header.length);
      return;
    }
    ProbeStatus status;
    std::memcpy(&status, message.payload.data(), sizeof(status));
    SPDLOG_DEBUG("received ProbeStatus seq={} timestamp_ns={}", status.sequence,
                 status.timestamp_ns);
    publish(status);
    break;
  }
  case MessageType::Log: {
    if (message.header.length != sizeof(LogPayload)) {
      SPDLOG_WARN("invalid log payload length: {}", message.header.length);
      return;
    }
    LogPayload log;
    std::memcpy(&log, message.payload.data(), sizeof(log));
    log.text[kLogLineCapacity - 1] = '\0';
    SPDLOG_DEBUG("received log line source={} seq={} {}",
                 static_cast<std::uint32_t>(log.source), log.sequence,
                 log.text.data());
    publish_log(log);
    break;
  }
  default:
    SPDLOG_DEBUG("unknown message type {}",
                 static_cast<std::uint32_t>(message.header.type));
    break;
  }
}

void Client::run() {
  SPDLOG_DEBUG("opsd client thread running");

  if (!ring_ready_) {
    SPDLOG_WARN("io_uring unavailable; using poll fallback");
    fallback_poll();
  } else {
    const bool clean = run_uring();
    io_uring_queue_exit(&ring_);
    ring_ready_ = false;
    SPDLOG_DEBUG("io_uring ring closed");

    if (!clean && running_.load(std::memory_order_relaxed)) {
      SPDLOG_WARN("io_uring client stopped; using poll fallback");
      fallback_poll();
    }
  }

  connected_.store(false, std::memory_order_relaxed);
  SPDLOG_DEBUG("opsd client thread stopped");
}

bool Client::run_uring() {
  sockaddr_un address{};
  const socklen_t addr_len = probe_socket_address(address);
  if (addr_len == 0) {
    SPDLOG_ERROR("probe socket address is invalid");
    return false;
  }

  unsigned failures = 0;

  while (running_.load(std::memory_order_relaxed)) {
    if (failures == 0) {
      SPDLOG_DEBUG("connecting to abstract socket @{}", kProbeSocketName);
    }

    // Connect non-blocking so shutdown is never stuck in connect().  The
    // socket is switched back to blocking before handing it to io_uring.
    const int fd =
        ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
      SPDLOG_WARN("cannot create opsd socket: {}", errno_text(errno));
      if (!sleep_while_running(running_, std::chrono::seconds(1))) {
        break;
      }
      continue;
    }

    if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), addr_len) !=
        0) {
      [[maybe_unused]] const int error = errno;
      ::close(fd);
      ++failures;
      if (failures == 1 || (failures % 10) == 0) {
        SPDLOG_DEBUG("connect to @{} failed: {} (attempt {})", kProbeSocketName,
                     errno_text(error), failures);
      }
      if (!sleep_while_running(running_, std::chrono::milliseconds{250})) {
        break;
      }
      continue;
    }

    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) {
      SPDLOG_WARN("cannot switch opsd socket to blocking mode: {}",
                  errno_text(errno));
    }

    failures = 0;
    reset_logs();
    connected_.store(true, std::memory_order_relaxed);
    SPDLOG_INFO("connected to opsd @{} (fd={})", kProbeSocketName, fd);

    const bool clean = receive_frames(fd);

    connected_.store(false, std::memory_order_relaxed);
    ::close(fd);

    if (!clean) {
      SPDLOG_ERROR("fatal io_uring error while receiving probe frames");
      return false;
    }
    if (!running_.load(std::memory_order_relaxed)) {
      break;
    }

    SPDLOG_DEBUG("opsd connection closed; reconnecting");
    if (!sleep_while_running(running_, std::chrono::milliseconds{500})) {
      break;
    }
  }

  return true;
}

bool Client::receive_frames(int fd) {
  unsigned timeouts = 0;

  while (running_.load(std::memory_order_relaxed)) {
    auto *sqe = io_uring_get_sqe(&ring_);
    if (sqe == nullptr) {
      SPDLOG_ERROR("no io_uring SQE available for recv");
      return false;
    }

    // incoming_ is a stable member so the kernel can write to it while the
    // recv request is outstanding.  Only one recv is submitted at a time.
    io_uring_prep_recv(sqe, fd, &incoming_, sizeof(incoming_), 0);
    io_uring_sqe_set_data64(sqe, 1);

    const int submitted = io_uring_submit(&ring_);
    if (submitted < 0) {
      SPDLOG_ERROR("io_uring_submit(recv) failed: {}", errno_text(-submitted));
      return false;
    }

    for (;;) {
      if (!running_.load(std::memory_order_relaxed)) {
        return true;
      }

      struct io_uring_cqe *cqe = nullptr;
      struct __kernel_timespec ts{};
      ts.tv_sec = 0;
      ts.tv_nsec = 500000000L;

      const int result = io_uring_wait_cqe_timeout(&ring_, &cqe, &ts);
      if (result == -ETIME) {
        ++timeouts;
        if ((timeouts % 10) == 0) {
          SPDLOG_DEBUG("waiting for a probe frame ({}s)", timeouts / 2);
        }
        continue; // The recv is still pending; do not submit another.
      }
      if (result == -EINTR) {
        continue;
      }
      if (result < 0) {
        SPDLOG_ERROR("io_uring_wait_cqe_timeout failed: {}",
                     errno_text(-result));
        return false;
      }

      const ssize_t received = cqe->res;
      io_uring_cqe_seen(&ring_, cqe);
      timeouts = 0;

      if (received == 0) {
        SPDLOG_DEBUG("opsd closed the connection");
        return true;
      }

      if (received < 0) {
        const int error = -static_cast<int>(received);
        if (error == EINTR) {
          SPDLOG_DEBUG("recv interrupted, retrying");
          break; // Resubmit the recv.
        }
        if (error == EAGAIN || error == EWOULDBLOCK) {
          SPDLOG_DEBUG("recv would block, retrying");
          std::this_thread::sleep_for(std::chrono::milliseconds{10});
          break; // Resubmit the recv.
        }
        SPDLOG_DEBUG("recv failed: {}", errno_text(error));
        return true;
      }

      handle_message(incoming_, received);
      break; // Submit the next recv.
    }
  }

  return true;
}

void Client::fallback_poll() {
  int fd{-1};
  sockaddr_un address{};
  const auto addr_len = probe_socket_address(address);

  auto retry_at = std::chrono::steady_clock::now();

  while (running_.load(std::memory_order_relaxed)) {
    if (fd < 0) {
      const auto now = std::chrono::steady_clock::now();
      if (now < retry_at) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }

      if (addr_len > 0) {
        fd =
            ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd >= 0) {
          if (connect(fd, reinterpret_cast<const sockaddr *>(&address),
                      addr_len) == 0) {
            reset_logs();
            connected_.store(true, std::memory_order_relaxed);
            SPDLOG_DEBUG("poll fallback connected to @{}", kProbeSocketName);
            retry_at = now;
          } else {
            const auto e = errno;
            if (e != EINPROGRESS && e != EALREADY) {
              SPDLOG_DEBUG("poll fallback connect failed: {}", errno_text(e));
              ::close(fd);
              fd = -1;
              connected_.store(false, std::memory_order_relaxed);
              retry_at = now + std::chrono::seconds(1);
            } else {
              ::close(fd);
              fd = -1;
              retry_at = now + std::chrono::milliseconds(200);
            }
          }
        } else {
          connected_.store(false, std::memory_order_relaxed);
          retry_at = now + std::chrono::seconds(1);
        }
      } else {
        retry_at = now + std::chrono::seconds(1);
      }

      if (fd < 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
    }

    pollfd pfd{fd, POLLIN, 0};
    const int ready = ::poll(&pfd, 1, 200);

    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      SPDLOG_DEBUG("poll fallback poll failed: {}", errno_text(errno));
      ::close(fd);
      fd = -1;
      connected_.store(false, std::memory_order_relaxed);
      retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      continue;
    }
    if (ready == 0) {
      continue;
    }

    for (;;) {
      Message incoming{};
      const auto n = ::recv(fd, &incoming, sizeof(incoming), 0);
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          break;
        }
        SPDLOG_DEBUG("poll fallback recv failed: {}", errno_text(errno));
        ::close(fd);
        fd = -1;
        connected_.store(false, std::memory_order_relaxed);
        retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        break;
      }
      if (n == 0) {
        SPDLOG_DEBUG("poll fallback: opsd closed the connection");
        ::close(fd);
        fd = -1;
        connected_.store(false, std::memory_order_relaxed);
        retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        break;
      }
      handle_message(incoming, n);
    }
  }

  if (fd >= 0) {
    ::close(fd);
  }
  connected_.store(false, std::memory_order_relaxed);
}

} // namespace opsd
