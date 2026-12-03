#include "config.h"
#include "journal_reader.hpp"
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
using opsd::LogPayload;
using opsd::make_log_message;
using opsd::make_status_message;
using opsd::Message;
using opsd::message_size;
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
      "The daemon serves probe status frames and followed journal lines over\n"
      "an abstract Unix socket; it does not write a status file.\n"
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

[[nodiscard]] bool send_message(int fd, const Message &message) {
  const auto expected = static_cast<ssize_t>(message_size(message));
  for (;;) {
    const auto sent = ::send(fd, &message, static_cast<size_t>(expected),
                             MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent == expected) {
      return true;
    }
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
}

/// io_uring-backed probe server.  Accepts dashboard connections and broadcasts
/// probe status frames plus followed journal lines to every client.
class Server {
public:
  struct Connection {
    int fd{-1};
    std::uint64_t log_cutoff{0};
  };

  explicit Server(opsd::JournalReader *journal) : journal_(journal) {}
  ~Server() {
    if (ring_initialized_) {
      io_uring_queue_exit(&ring_);
    }
    for (const auto &client : clients_) {
      ::close(client.fd);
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

    const int ret = io_uring_queue_init(64, &ring_, 0);
    if (ret < 0) {
      spdlog::error("io_uring queue init failed: {}", -ret);
      return false;
    }
    ring_initialized_ = true;

    if (!arm_accept()) {
      return false;
    }

    spdlog::info("serving probe status on abstract Unix socket @{}",
                 kProbeSocketName);
    SPDLOG_DEBUG("io_uring server ring initialized (depth 64)");
    return true;
  }

  /// Wait for an accept or send event for up to @p timeout_ms.  Exactly one
  /// accept request is kept in flight, so repeated timeouts never duplicate
  /// io_uring poll requests.
  void process_events(const ProbeStatus &status, std::int64_t timeout_ms) {
    if (!arm_accept()) {
      return;
    }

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

    unsigned head = 0;
    io_uring_for_each_cqe(&ring_, head, cqe) {
      handle_cqe(cqe, status);
      io_uring_cqe_seen(&ring_, cqe);
    }
  }

  /// Send @p status to every connected client through io_uring.
  void broadcast(const ProbeStatus &status) {
    if (clients_.empty()) {
      return;
    }

    const Message message = make_status_message(status);
    const auto bytes = message_size(message);

    unsigned pending = 0;
    for (const auto &client : clients_) {
      auto *sqe = io_uring_get_sqe(&ring_);
      if (sqe == nullptr) {
        spdlog::warn("no io_uring SQE available for send");
        break;
      }
      io_uring_prep_send(sqe, client.fd, &message, bytes,
                         MSG_NOSIGNAL | MSG_DONTWAIT);
      io_uring_sqe_set_data64(sqe,
                              kSendTag | static_cast<std::uint64_t>(client.fd));
      ++pending;
    }
    if (pending == 0) {
      return;
    }

    const int submitted = io_uring_submit(&ring_);
    if (submitted < 0) {
      spdlog::error("io_uring_submit(send) failed: {}", errno_text(-submitted));
      return;
    }

    SPDLOG_DEBUG("broadcasting seq={} to {} client(s)", status.sequence,
                 pending);

    unsigned completed = 0;
    while (completed < pending) {
      struct io_uring_cqe *cqe = nullptr;
      struct __kernel_timespec ts{};
      ts.tv_sec = 1;
      ts.tv_nsec = 0;

      const int wait_ret = io_uring_wait_cqe_timeout(&ring_, &cqe, &ts);
      if (wait_ret < 0) {
        if (wait_ret == -ETIME || wait_ret == -EINTR) {
          spdlog::warn("timed out waiting for send completions ({} of {})",
                       completed, pending);
          break;
        }
        spdlog::error("io_uring wait failed during broadcast: {}", -wait_ret);
        break;
      }

      const std::uint64_t user_data = io_uring_cqe_get_data64(cqe);
      if (user_data == kAcceptTag) {
        handle_accept(cqe, status);
      } else if ((user_data & kSendTag) != 0) {
        handle_send(cqe);
        ++completed;
      } else {
        SPDLOG_DEBUG("unexpected io_uring completion user_data={:#x}",
                     user_data);
      }
      io_uring_cqe_seen(&ring_, cqe);
    }
  }

  /// Send one followed journal line to every client that is not already covered
  /// by its initial backlog.  Journal lines are best effort: a slow client
  /// skips a line instead of stalling the probe loop.
  void broadcast_log(const LogPayload &record) {
    if (clients_.empty()) {
      return;
    }

    const Message message = make_log_message(record);
    for (auto it = clients_.begin(); it != clients_.end();) {
      if (record.sequence < it->log_cutoff) {
        ++it;
        continue;
      }

      if (send_message(it->fd, message)) {
        ++it;
        continue;
      }

      const int error = errno;
      if (error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS) {
        SPDLOG_DEBUG("dropping journal line for slow client fd={}", it->fd);
        ++it;
        continue;
      }

      SPDLOG_DEBUG("journal send to fd={} failed: {}", it->fd,
                   errno_text(error));
      ::close(it->fd);
      it = clients_.erase(it);
    }
  }

  [[nodiscard]] int listen_fd() const noexcept { return listen_fd_; }
  [[nodiscard]] const std::vector<Connection> &clients() const noexcept {
    return clients_;
  }

private:
  static constexpr std::uint64_t kAcceptTag = 1ULL << 63;
  static constexpr std::uint64_t kSendTag = 1ULL << 62;

  [[nodiscard]] bool arm_accept() {
    if (accept_pending_) {
      return true;
    }

    auto *sqe = io_uring_get_sqe(&ring_);
    if (sqe == nullptr) {
      spdlog::warn("no io_uring SQE available for accept");
      return false;
    }

    io_uring_prep_accept(sqe, listen_fd_, nullptr, nullptr,
                         SOCK_CLOEXEC | SOCK_NONBLOCK);
    io_uring_sqe_set_data64(sqe, kAcceptTag);
    const int submitted = io_uring_submit(&ring_);
    if (submitted < 0) {
      spdlog::error("io_uring_submit(accept) failed: {}",
                    errno_text(-submitted));
      return false;
    }
    accept_pending_ = true;
    return true;
  }

  void handle_cqe(struct io_uring_cqe *cqe, const ProbeStatus &status) {
    const std::uint64_t user_data = io_uring_cqe_get_data64(cqe);
    if (user_data == kAcceptTag) {
      handle_accept(cqe, status);
    } else if ((user_data & kSendTag) != 0) {
      handle_send(cqe);
    } else {
      SPDLOG_DEBUG("unexpected io_uring completion user_data={:#x}", user_data);
    }
  }

  void handle_accept(struct io_uring_cqe *cqe, const ProbeStatus &status) {
    accept_pending_ = false;
    const int fd = cqe->res;
    if (fd < 0) {
      if (fd != -ECANCELED) {
        SPDLOG_DEBUG("accept failed: {}", errno_text(-fd));
      }
    } else {
      bool ready = send_message(fd, make_status_message(status));
      std::uint64_t cutoff = 0;

      if (ready && journal_ != nullptr) {
        auto backlog = journal_->backlog(opsd::JournalReader::kRecentCapacity);
        cutoff = backlog.cutoff;
        for (const auto &record : backlog.lines) {
          if (!send_message(fd, make_log_message(record))) {
            ready = false;
            break;
          }
        }
      }

      if (ready) {
        clients_.push_back(Connection{fd, cutoff});
        SPDLOG_DEBUG("dashboard connected (fd={}, clients={})", fd,
                     clients_.size());
      } else {
        SPDLOG_DEBUG("cannot send initial dashboard frames to fd={}: {}", fd,
                     errno_text(errno));
        ::close(fd);
      }
    }

    if (!arm_accept()) {
      spdlog::error("cannot re-arm accept request");
    }
  }

  void handle_send(struct io_uring_cqe *cqe) {
    const std::uint64_t user_data = io_uring_cqe_get_data64(cqe);
    const int fd = static_cast<int>(user_data & ~(kAcceptTag | kSendTag));
    constexpr auto kStatusBytes =
        static_cast<ssize_t>(sizeof(opsd::MessageHeader) + sizeof(ProbeStatus));
    if (cqe->res != kStatusBytes) {
      if (cqe->res < 0) {
        SPDLOG_DEBUG("send to fd={} failed: {}", fd,
                     errno_text(static_cast<int>(-cqe->res)));
      } else {
        SPDLOG_DEBUG("short send to fd={}: {} bytes", fd, cqe->res);
      }
      drop_client(fd);
    }
  }

  void drop_client(int fd) {
    const auto found = std::find_if(
        clients_.begin(), clients_.end(),
        [fd](const Connection &client) { return client.fd == fd; });
    if (found != clients_.end()) {
      ::close(fd);
      clients_.erase(found);
      SPDLOG_DEBUG("dashboard disconnected (fd={}, clients={})", fd,
                   clients_.size());
    }
  }

  struct io_uring ring_{};
  int listen_fd_{-1};
  bool ring_initialized_{false};
  bool accept_pending_{false};
  opsd::JournalReader *journal_{nullptr};
  std::vector<Connection> clients_;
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

  opsd::JournalReader journal;
  journal.start();

  Server server(&journal);
  if (!server.start()) {
    journal.stop();
    return 1;
  }

  ProbeStatus status;
  ProbeStatus previous;
  auto next_probe = std::chrono::steady_clock::now();

  while (g_running != 0) {
    for (const auto &record : journal.take_pending(32)) {
      server.broadcast_log(record);
    }

    const auto now = std::chrono::steady_clock::now();

    if (now >= next_probe) {
      previous = status;
      status = prober.probe_all();
      log_transitions(previous, status);
      SPDLOG_DEBUG("probe cycle complete: seq={} clients={}", status.sequence,
                   server.clients().size());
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

  journal.stop();
  return 0;
}
