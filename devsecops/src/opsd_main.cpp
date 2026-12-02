#include "config.h"
#include "opsd_ipc.hpp"
#include "opsd_service.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <getopt.h>
#include <liburing.h>
#include <poll.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using opsd::kProbeCount;
using opsd::kProbeLabels;
using opsd::kProbeSocketName;
using opsd::probe_socket_address;
using opsd::ProbeStatus;
using opsd::to_string;

constexpr const char *kProgram = "opsd";

volatile std::sig_atomic_t g_running = 1;

extern "C" void handle_signal(int) { g_running = 0; }

struct Options {
  std::chrono::milliseconds interval{3000};
  std::chrono::milliseconds icmp_timeout{3000};
  std::string ping_target{"1.1.1.1"};
  std::string uplink_interface{"enxe0"};
  std::string bond_interface{"bond0"};
  std::string ufw_config{"/etc/ufw/ufw.conf"};
  bool once{false};
};

enum class ParseOutcome { Run, ExitSuccess, ExitFailure };

[[nodiscard]] std::string errno_text(int error) {
  return std::error_code{error, std::generic_category()}.message();
}

[[nodiscard]] bool parse_uint(std::string_view text, std::uint64_t &value) {
  if (text.empty()) {
    return false;
  }
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  return error == std::errc{} && end == text.data() + text.size();
}

void print_usage(std::FILE *stream) {
  std::fprintf(
      stream,
      "Usage: %s [OPTIONS]\n"
      "\n"
      "Native Linux service prober for the devsecops dashboard.\n"
      "The daemon serves ProbeStatus frames over an abstract Unix socket;\n"
      "it does not write a status file.\n"
      "\n"
      "Options:\n"
      "  -i, --interval SECONDS   Probe interval in seconds (default: 3)\n"
      "  -p, --ping-target ADDR   IPv4 host probed with ICMP (default: "
      "1.1.1.1)\n"
      "  -u, --uplink IFACE       Uplink/WAN interface (default: enxe0)\n"
      "  -b, --bond IFACE         Bond interface checked with NetworkManager\n"
      "                           (default: bond0)\n"
      "  -t, --timeout MS         ICMP timeout in milliseconds (default: "
      "3000)\n"
      "      --ufw-config PATH    UFW configuration file (default: "
      "/etc/ufw/ufw.conf)\n"
      "  -1, --once               Probe once, print to stdout, and exit\n"
      "  -h, --help               Show this help\n"
      "  -V, --version            Show version\n",
      kProgram);
}

[[nodiscard]] ParseOutcome parse_options(int argc, char **argv,
                                         Options &options) {
  enum LongOption {
    kOnce = 1000,
    kUfwConfig,
  };

  static const option long_options[] = {
      {"interval", required_argument, nullptr, 'i'},
      {"ping-target", required_argument, nullptr, 'p'},
      {"uplink", required_argument, nullptr, 'u'},
      {"bond", required_argument, nullptr, 'b'},
      {"timeout", required_argument, nullptr, 't'},
      {"ufw-config", required_argument, nullptr, kUfwConfig},
      {"once", no_argument, nullptr, kOnce},
      {"help", no_argument, nullptr, 'h'},
      {"version", no_argument, nullptr, 'V'},
      {nullptr, 0, nullptr, 0},
  };

  opterr = 0;
  for (;;) {
    const int choice =
        ::getopt_long(argc, argv, "i:p:u:b:t:1hV", long_options, nullptr);
    if (choice == -1) {
      break;
    }

    switch (choice) {
    case 'i': {
      std::uint64_t value = 0;
      if (!parse_uint(optarg, value) || value == 0 || value > 86400) {
        std::fprintf(stderr, "%s: invalid interval '%s'\n", kProgram, optarg);
        return ParseOutcome::ExitFailure;
      }
      options.interval = std::chrono::milliseconds{value * 1000};
      break;
    }
    case 'p':
      if (*optarg == '\0') {
        std::fprintf(stderr, "%s: ping target must not be empty\n", kProgram);
        return ParseOutcome::ExitFailure;
      }
      options.ping_target = optarg;
      break;
    case 'u':
      if (*optarg == '\0') {
        std::fprintf(stderr, "%s: uplink interface must not be empty\n",
                     kProgram);
        return ParseOutcome::ExitFailure;
      }
      options.uplink_interface = optarg;
      break;
    case 'b':
      if (*optarg == '\0') {
        std::fprintf(stderr, "%s: bond interface must not be empty\n",
                     kProgram);
        return ParseOutcome::ExitFailure;
      }
      options.bond_interface = optarg;
      break;
    case 't': {
      std::uint64_t value = 0;
      if (!parse_uint(optarg, value) || value == 0 || value > 600000) {
        std::fprintf(stderr, "%s: invalid timeout '%s'\n", kProgram, optarg);
        return ParseOutcome::ExitFailure;
      }
      options.icmp_timeout = std::chrono::milliseconds{value};
      break;
    }
    case kUfwConfig:
      if (*optarg == '\0') {
        std::fprintf(stderr, "%s: UFW config path must not be empty\n",
                     kProgram);
        return ParseOutcome::ExitFailure;
      }
      options.ufw_config = optarg;
      break;
    case '1':
    case kOnce:
      options.once = true;
      break;
    case 'h':
      print_usage(stdout);
      return ParseOutcome::ExitSuccess;
    case 'V':
      std::printf("%s %s\n", PROJECT_NAME, PROJECT_VERSION);
      return ParseOutcome::ExitSuccess;
    case '?':
    default:
      std::fprintf(stderr, "%s: invalid option; use --help\n", kProgram);
      return ParseOutcome::ExitFailure;
    }
  }

  if (optind < argc) {
    std::fprintf(stderr, "%s: unexpected argument '%s'\n", kProgram,
                 argv[optind]);
    return ParseOutcome::ExitFailure;
  }
  return ParseOutcome::Run;
}

[[nodiscard]] bool send_status(int fd, const ProbeStatus &status) {
  for (;;) {
    const auto sent =
        ::send(fd, &status, sizeof(status), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent == static_cast<ssize_t>(sizeof(status))) {
      return true;
    }
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
}

struct ClientInfo {
  int fd{-1};
};

/// io_uring-backed probe server.  Accepts dashboard connections and broadcasts
/// ProbeStatus frames to all connected clients using async I/O operations.
class Server {
public:
  Server() = default;
  ~Server() {
    io_uring_queue_exit(&ring_);
    for (const int fd : clients_) {
      ::close(fd);
    }
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
    }
  }

  Server(const Server &) = delete;
  Server &operator=(const Server &) = delete;

  [[nodiscard]] bool start() {
    listen_fd_ =
        ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listen_fd_ < 0) {
      spdlog::error("cannot create probe socket: {}", errno_text(errno));
      return false;
    }

    sockaddr_un address{};
    const auto length = probe_socket_address(address);
    if (length == 0) {
      spdlog::error("probe socket name is too long");
      return false;
    }
    if (::bind(listen_fd_, reinterpret_cast<const sockaddr *>(&address),
               length) < 0) {
      spdlog::error("cannot bind abstract probe socket: {}", errno_text(errno));
      return false;
    }
    if (::listen(listen_fd_, 4) < 0) {
      spdlog::error("cannot listen on probe socket: {}", errno_text(errno));
      return false;
    }

    const int ret = io_uring_queue_init(128, &ring_, 0);
    if (ret < 0) {
      spdlog::error("io_uring queue init failed: {}", -ret);
      return false;
    }

    spdlog::info("serving probe status on abstract Unix socket @{}",
                 kProbeSocketName);
    return true;
  }

  /// Submit poll_add operations for the listen socket and all connected
  /// clients, wait for completions with the given timeout, and process
  /// events (accepts, disconnects).
  void process_events(const ProbeStatus &status, std::int64_t timeout_ms) {
    // Register poll on listen socket
    if (listen_fd_ >= 0) {
      if (auto *sqe = io_uring_get_sqe(&ring_); sqe != nullptr) {
        io_uring_prep_poll_add(sqe, listen_fd_, POLLIN);
        sqe->user_data = 0; // listen socket sentinel
      }
    }

    // Register poll on each client socket for disconnect detection
    for (const int fd : clients_) {
      if (auto *sqe = io_uring_get_sqe(&ring_); sqe != nullptr) {
        io_uring_prep_poll_add(sqe, fd, POLLIN | POLLRDHUP | POLLHUP | POLLERR);
        sqe->user_data =
            static_cast<std::uint64_t>(fd) | (1ULL << 63); // client sentinel
      }
    }

    // Submit all poll registrations
    io_uring_submit(&ring_);

    // Wait for completions with timeout
    struct io_uring_cqe *cqe = nullptr;
    struct __kernel_timespec ts{};
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = (timeout_ms % 1000) * 1000000LL;
    const int wait_ret = io_uring_wait_cqe_timeout(&ring_, &cqe, &ts);

    if (wait_ret < 0) {
      if (wait_ret == -ETIME || wait_ret == -EINTR) {
        return;
      }
      spdlog::error("io_uring wait failed: {}", -wait_ret);
      return;
    }

    // Drain all available completions
    unsigned head = 0;
    io_uring_for_each_cqe(&ring_, head, cqe) {
      process_cqe(cqe, status);
      io_uring_cqe_seen(&ring_, cqe);
    }
  }

  /// Send status to all connected clients via io_uring send operations.
  void broadcast(const ProbeStatus &status) {
    if (clients_.empty()) {
      return;
    }

    for (const int fd : clients_) {
      if (auto *sqe = io_uring_get_sqe(&ring_); sqe != nullptr) {
        io_uring_prep_send(sqe, fd, &status, sizeof(status),
                           MSG_NOSIGNAL | MSG_DONTWAIT);
        sqe->user_data = static_cast<std::uint64_t>(fd) | (1ULL << 62);
      }
    }

    io_uring_submit(&ring_);

    // Wait for all send completions
    unsigned expected = static_cast<unsigned>(clients_.size());
    unsigned completed = 0;
    while (completed < expected) {
      struct io_uring_cqe *cqe = nullptr;
      const int ret = io_uring_wait_cqe_timeout(&ring_, &cqe, nullptr);
      if (ret < 0) {
        break;
      }
      const auto fd = static_cast<int>(cqe->user_data & ~(1ULL << 62));
      if (cqe->res < 0 || cqe->res != static_cast<ssize_t>(sizeof(status))) {
        drop_client(fd);
      }
      io_uring_cqe_seen(&ring_, cqe);
      ++completed;
    }
  }

  [[nodiscard]] int listen_fd() const noexcept { return listen_fd_; }
  [[nodiscard]] const std::vector<int> &clients() const noexcept {
    return clients_;
  }

private:
  void process_cqe(struct io_uring_cqe *cqe, const ProbeStatus &status) {
    const auto user_data = cqe->user_data;

    // Listen socket event (bit 63 set, bit 62 clear)
    if ((user_data & (1ULL << 63)) != 0 && (user_data & (1ULL << 62)) == 0) {
      // Accept all pending connections
      for (;;) {
        const int client = ::accept4(listen_fd_, nullptr, nullptr,
                                     SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (client < 0) {
          if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
          }
          if (errno == EINTR) {
            continue;
          }
          break;
        }
        if (send_status(client, status)) {
          clients_.push_back(client);
          spdlog::debug("dashboard connected to probe socket");
        } else {
          ::close(client);
        }
      }
      return;
    }

    // Client fd event (bit 62 set)
    if ((user_data & (1ULL << 62)) != 0) {
      const auto fd =
          static_cast<int>(user_data & ~(1ULL << 63) & ~(1ULL << 62));
      const auto events = cqe->res;
      if ((events & (POLLRDHUP | POLLHUP | POLLERR | POLLNVAL)) != 0) {
        drop_client(fd);
      }
      return;
    }

    // Send completion (bit 62 set, bit 63 clear)
    if ((user_data & (1ULL << 62)) != 0 && (user_data & (1ULL << 63)) == 0) {
      const auto fd =
          static_cast<int>(user_data & ~(1ULL << 63) & ~(1ULL << 62));
      if (cqe->res < 0 || cqe->res != static_cast<ssize_t>(sizeof(status))) {
        drop_client(fd);
      }
      return;
    }
  }

  void drop_client(int fd) {
    const auto found = std::find(clients_.begin(), clients_.end(), fd);
    if (found != clients_.end()) {
      ::close(fd);
      clients_.erase(found);
      spdlog::debug("dashboard disconnected from probe socket");
    }
  }

  struct io_uring ring_{};
  int listen_fd_{-1};
  std::vector<int> clients_;
};

void print_status(const ProbeStatus &status) {
  for (std::size_t index = 0; index < kProbeCount; ++index) {
    const auto value = to_string(status[index]);
    std::printf("%s,%.*s\n", kProbeLabels[index],
                static_cast<int>(value.size()), value.data());
  }
}

void log_transitions(const ProbeStatus &previous, const ProbeStatus &current) {
  const bool first_pass = previous.sequence == 0;
  for (std::size_t index = 0; index < kProbeCount; ++index) {
    if (first_pass || previous[index] != current[index]) {
      spdlog::info("{}: {}", kProbeLabels[index], to_string(current[index]));
    }
  }
}

} // namespace

int main(int argc, char **argv) {
  spdlog::set_default_logger(spdlog::stderr_color_mt(kProgram));
  spdlog::set_level(SPDLOG_DEFAULT_LEVEL);
  spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");

  Options options;
  const auto parsed = parse_options(argc, argv, options);
  if (parsed == ParseOutcome::ExitSuccess) {
    return 0;
  }
  if (parsed == ParseOutcome::ExitFailure) {
    return 1;
  }

  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);
  std::signal(SIGPIPE, SIG_IGN);

  opsd::Config config;
  config.internet_target = options.ping_target;
  config.uplink_interface = options.uplink_interface;
  config.bond_interface = options.bond_interface;
  config.ufw_config = options.ufw_config;
  config.icmp_timeout = options.icmp_timeout;

  opsd::Prober prober(std::move(config));

  if (options.once) {
    print_status(prober.probe_all());
    return 0;
  }

  Server server;
  if (!server.start()) {
    return 1;
  }

  ProbeStatus status;
  ProbeStatus previous;
  auto next_probe = std::chrono::steady_clock::now();

  while (g_running != 0) {
    const auto now = std::chrono::steady_clock::now();

    if (now >= next_probe) {
      previous = status;
      status = prober.probe_all();
      log_transitions(previous, status);
      server.broadcast(status);
      next_probe = std::chrono::steady_clock::now() + options.interval;
      continue;
    }

    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(next_probe - now);
    const int timeout =
        static_cast<int>(std::clamp<std::int64_t>(remaining.count(), 0, 1000));

    server.process_events(status, timeout);
  }

  return 0;
}
