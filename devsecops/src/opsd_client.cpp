#include "opsd_client.hpp"

#include "opsd_ipc.hpp"

#include <liburing.h>
#include <spdlog/spdlog.h>

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

namespace opsd {

Client::Client() {}

Client::~Client() {
  running_.store(false, std::memory_order_relaxed);
  if (thread_.joinable()) {
    // Wake the thread up so it can observe running_==false and exit
    struct io_uring_cqe *cqe = cqe_;
    io_uring_get_sqe(&ring_);
    io_uring_submit(&ring_);
    io_uring_wait_cqe_timeout(&ring_, &cqe, nullptr);
    if (cqe) {
      io_uring_cqe_seen(&ring_, cqe);
    }
    io_uring_queue_exit(&ring_);
    thread_.join();
  }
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

void Client::run() {
  // Create an io_uring ring with 64 entries
  int ret = io_uring_queue_init(64, &ring_, 0);
  if (ret < 0) {
    spdlog::warn("io_uring queue init failed ({}); falling back to poll", -ret);
    fallback_poll();
    return;
  }

  int sock_fd =
      socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (sock_fd < 0) {
    spdlog::warn("cannot create socket for io_uring: {}", -errno);
    io_uring_queue_exit(&ring_);
    fallback_poll();
    return;
  }

  // Connect to the daemon's abstract socket @opsd
  sockaddr_un address{};
  const auto addr_len = probe_socket_address(address);
  if (addr_len > 0 &&
      connect(sock_fd, reinterpret_cast<const sockaddr *>(&address),
              addr_len) == 0) {
    connected_.store(true, std::memory_order_relaxed);
  } else {
    ::close(sock_fd);
    io_uring_queue_exit(&ring_);
    fallback_poll();
    return;
  }

  // Register the socket fd with io_uring
  {
    int files[1] = {sock_fd};
    ret = io_uring_register_files(&ring_, files, 1);
    if (ret < 0) {
      spdlog::warn("io_uring register files failed ({}): falling back to poll",
                   -ret);
      ::close(sock_fd);
      io_uring_queue_exit(&ring_);
      fallback_poll();
      return;
    }
  }

  // Main I/O loop
  while (running_.load(std::memory_order_relaxed)) {
    // Submit a recvmsg operation to read a ProbeStatus frame
    struct io_uring_sqe *sqe = io_uring_get_sqe(&ring_);
    if (!sqe) {
      break;
    }

    // Use recvmsg with a minimal msghdr to read sizeof(ProbeStatus) bytes
    struct iovec iov;
    iov.iov_base = &incoming_;
    iov.iov_len = sizeof(incoming_);

    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_name = nullptr;
    msg.msg_namelen = 0;

    io_uring_prep_recvmsg(sqe, sock_fd, &msg, 0);

    io_uring_submit(&ring_);

    // Wait for completion with ~500ms timeout (original poll interval)
    // io_uring_wait_cqe_timeout takes a pointer to __kernel_timespec
    // 500ms = {0, 500000000} nanoseconds
    struct __kernel_timespec ts{};
    ts.tv_sec = 0;
    ts.tv_nsec = 500000000L;

    ret = io_uring_wait_cqe_timeout(&ring_, &cqe_, &ts);
    if (ret < 0) {
      io_uring_cqe_seen(&ring_, cqe_);
      continue;
    }

    ssize_t n = cqe_->res;
    if (n < 0) {
      if (errno == EINTR) {
        io_uring_cqe_seen(&ring_, cqe_);
        continue;
      }
      if (errno == EAGAIN) {
        io_uring_cqe_seen(&ring_, cqe_);
        continue;
      }
      ::close(sock_fd);
      connected_.store(false, std::memory_order_relaxed);
      io_uring_cqe_seen(&ring_, cqe_);
      break;
    }

    if ((size_t)n == sizeof(incoming_)) {
      publish(incoming_);
    }

    io_uring_cqe_seen(&ring_, cqe_);
  }

  ::close(sock_fd);
  io_uring_queue_exit(&ring_);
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
            connected_.store(true, std::memory_order_relaxed);
            retry_at = now;
          } else {
            const auto e = errno;
            if (e != EINPROGRESS && e != EALREADY) {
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
      ProbeStatus incoming{};
      const auto n = ::recv(fd, &incoming, sizeof(incoming), 0);
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          break;
        }
        ::close(fd);
        fd = -1;
        connected_.store(false, std::memory_order_relaxed);
        retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        break;
      }
      if (n == 0) {
        ::close(fd);
        fd = -1;
        connected_.store(false, std::memory_order_relaxed);
        retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        break;
      }
      if (n == static_cast<ssize_t>(sizeof(incoming))) {
        publish(incoming);
      }
    }
  }

  if (fd >= 0) {
    ::close(fd);
  }
}

} // namespace opsd