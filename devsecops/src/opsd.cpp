#include "config.h"
#include "config.hpp"
#include "dmesg_reader.hpp"
#include "journal_reader.hpp"
#include "log_reader.hpp"
#include "opsd_ipc.hpp"
#include "opsd_service.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <future>
#include <getopt.h>
#include <liburing.h>
#include <list>
#include <mutex>
#include <poll.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <system_error>
#include <thread>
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

/// Maximum number of log lines dispatched per reader per main-loop iteration.
constexpr std::size_t kLogBatchSize = 32;

/// Cap on how long the main loop blocks waiting for events between log
/// dispatches.  Without this cap the loop could sit inside process_events()
/// for nearly the entire probe interval, delaying live journal/dmesg tails.
constexpr std::int64_t kMaxEventWaitMs = 100;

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
  std::size_t journal_recent_capacity{
      opsd::JournalReader::kDefaultRecentCapacity};
  std::size_t journal_pending_capacity{
      opsd::JournalReader::kDefaultPendingCapacity};
};

[[nodiscard]] Options load_options_from_config() {
  config::OpsdConfig opsd_config = config::load_opsd_config("/etc/opsd.conf");
  Options options;
  options.interval = std::chrono::duration_cast<std::chrono::milliseconds>(
      opsd_config.interval);
  options.icmp_timeout = opsd_config.icmp_timeout;
  options.ping_target = opsd_config.ping_target;
  options.uplink_interface = opsd_config.uplink_interface;
  options.bond_interface = opsd_config.bond_interface;
  options.ufw_config = opsd_config.ufw_config;
  options.once = opsd_config.once;
  options.journal_recent_capacity = opsd_config.journal_recent_capacity;
  options.journal_pending_capacity = opsd_config.journal_pending_capacity;
  return options;
}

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

/// IPC server. This is the third io_uring instance in opsd: it exclusively
/// owns the listener, client sockets, and per-client asynchronous send queues.
class Server {
public:
  struct Connection {
    int fd{-1};
    std::array<std::uint64_t, opsd::kLogSourceCount> cutoffs{};
    std::list<Message> outgoing;
    bool send_pending{false};
    bool write_wait_pending{false};
  };

  explicit Server(std::vector<opsd::LogReaderInterface *> readers)
      : readers_(std::move(readers)) {}

  ~Server() {
    if (ring_initialized_) {
      // Closing the ring cancels any accept/send/poll request still in flight.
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

  Server(Server &&) = delete;
  Server &operator=(Server &&) = delete;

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
    if (::listen(listen_fd_, 16) < 0) {
      spdlog::error("cannot listen on probe socket: {}", errno_text(errno));
      return false;
    }

    const int ret = io_uring_queue_init(128, &ring_, 0);
    if (ret < 0) {
      spdlog::error("IPC io_uring queue init failed: {}", -ret);
      return false;
    }
    ring_initialized_ = true;

    if (!arm_accept()) {
      return false;
    }

    spdlog::info("serving probe status on abstract Unix socket @{}",
                 kProbeSocketName);
    SPDLOG_DEBUG("IPC io_uring ring initialized (depth 128)");
    return true;
  }

  /// Process a completion without waiting longer than the caller's latency
  /// budget. Log producers never use this ring directly.
  void process_events(const ProbeStatus &status, std::int64_t timeout_ms) {
    if (!arm_accept()) {
      return;
    }

    struct io_uring_cqe *cqe = nullptr;
    struct __kernel_timespec timeout{};
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_nsec = (timeout_ms % 1000) * 1000000LL;

    const int waited = io_uring_wait_cqe_timeout(&ring_, &cqe, &timeout);
    if (waited < 0) {
      if (waited == -ETIME || waited == -EINTR) {
        return;
      }
      spdlog::error("IPC io_uring wait failed: {}", -waited);
      return;
    }

    unsigned head = 0;
    io_uring_for_each_cqe(&ring_, head, cqe) {
      handle_cqe(cqe, status);
      io_uring_cqe_seen(&ring_, cqe);
    }
  }

  /// Queue the newest status for each client. Pending status frames are
  /// coalesced, so a slow client cannot accumulate stale status snapshots.
  void broadcast(const ProbeStatus &status) {
    const Message message = make_status_message(status);
    for (auto it = clients_.begin(); it != clients_.end();) {
      auto current = it++;
      const int fd = current->fd;
      if (!enqueue_frame(*current, message, true) || !arm_send(*current)) {
        drop_client(fd);
      }
    }
  }

  /// Queue one log frame for clients whose source-specific backlog cutoff does
  /// not already include it. A full queue evicts the oldest queued log for
  /// that client; it never blocks either reader or the IPC event loop.
  void broadcast_log(const LogPayload &record) {
    const auto source = static_cast<std::size_t>(record.source);
    if (source >= opsd::kLogSourceCount) {
      SPDLOG_WARN("dropping log with unknown source {}",
                  static_cast<std::uint32_t>(record.source));
      return;
    }

    const Message message = make_log_message(record);
    for (auto it = clients_.begin(); it != clients_.end();) {
      auto current = it++;
      const int fd = current->fd;
      if (record.sequence < current->cutoffs[source]) {
        continue;
      }
      if (!enqueue_frame(*current, message, false)) {
        // The bounded queue is full: apply backpressure to this client only.
        continue;
      }
      if (!arm_send(*current)) {
        drop_client(fd);
      }
    }
  }

  [[nodiscard]] std::size_t clients() const noexcept { return clients_.size(); }

private:
  static constexpr std::uint64_t kAcceptTag = 1ULL << 63;
  static constexpr std::uint64_t kSendTag = 1ULL << 62;
  static constexpr std::uint64_t kWriteTag = 1ULL << 61;
  static constexpr std::size_t kMaxQueuedFramesPerClient = 128;

  [[nodiscard]] bool arm_accept() {
    if (accept_pending_) {
      return true;
    }

    auto *sqe = io_uring_get_sqe(&ring_);
    if (sqe == nullptr) {
      (void)io_uring_submit(&ring_);
      sqe = io_uring_get_sqe(&ring_);
    }
    if (sqe == nullptr) {
      spdlog::warn("no IPC io_uring SQE available for accept");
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

  /// Enqueue a status or log frame while keeping the queue bounded. The first
  /// element is immutable while a send is in flight and is never evicted.
  /// Status frames also evict an older log when necessary; log frames evict
  /// the oldest queued log so the tail stays current for a lagging client.
  [[nodiscard]] bool enqueue_frame(Connection &client, const Message &message,
                                   bool status_frame) {
    if (status_frame) {
      auto first_queued = client.outgoing.begin();
      if (client.send_pending && first_queued != client.outgoing.end()) {
        ++first_queued;
      }
      for (auto it = first_queued; it != client.outgoing.end();) {
        if (it->header.type == opsd::MessageType::Status) {
          it = client.outgoing.erase(it);
        } else {
          ++it;
        }
      }
    }

    if (client.outgoing.size() >= kMaxQueuedFramesPerClient) {
      auto begin = client.outgoing.begin();
      if (client.send_pending && begin != client.outgoing.end()) {
        ++begin;
      }
      const auto oldest_log =
          std::find_if(begin, client.outgoing.end(), [](const Message &queued) {
            return queued.header.type == opsd::MessageType::Log;
          });
      if (oldest_log != client.outgoing.end()) {
        client.outgoing.erase(oldest_log);
      }
    }

    if (client.outgoing.size() >= kMaxQueuedFramesPerClient) {
      return false;
    }

    if (status_frame) {
      auto insert_before = client.outgoing.begin();
      if (client.send_pending && insert_before != client.outgoing.end()) {
        ++insert_before;
      }
      client.outgoing.insert(insert_before, message);
    } else {
      client.outgoing.push_back(message);
    }
    return true;
  }

  [[nodiscard]] bool arm_send(Connection &client) {
    if (client.send_pending || client.write_wait_pending ||
        client.outgoing.empty()) {
      return true;
    }

    auto *sqe = io_uring_get_sqe(&ring_);
    if (sqe == nullptr) {
      (void)io_uring_submit(&ring_);
      sqe = io_uring_get_sqe(&ring_);
    }
    if (sqe == nullptr) {
      spdlog::warn("no IPC io_uring SQE available for send to fd={}",
                   client.fd);
      return false;
    }

    const Message &message = client.outgoing.front();
    io_uring_prep_send(sqe, client.fd, &message, message_size(message),
                       MSG_NOSIGNAL);
    io_uring_sqe_set_data64(sqe,
                            kSendTag | static_cast<std::uint64_t>(client.fd));
    const int submitted = io_uring_submit(&ring_);
    if (submitted < 0) {
      spdlog::error("io_uring_submit(send) failed: {}", errno_text(-submitted));
      return false;
    }
    client.send_pending = true;
    return true;
  }

  [[nodiscard]] bool arm_writable(Connection &client) {
    auto *sqe = io_uring_get_sqe(&ring_);
    if (sqe == nullptr) {
      (void)io_uring_submit(&ring_);
      sqe = io_uring_get_sqe(&ring_);
    }
    if (sqe == nullptr) {
      return false;
    }

    io_uring_prep_poll_add(sqe, client.fd, POLLOUT);
    io_uring_sqe_set_data64(sqe,
                            kWriteTag | static_cast<std::uint64_t>(client.fd));
    const int submitted = io_uring_submit(&ring_);
    if (submitted < 0) {
      spdlog::error("io_uring_submit(POLLOUT) failed: {}",
                    errno_text(-submitted));
      return false;
    }
    client.write_wait_pending = true;
    return true;
  }

  void handle_cqe(struct io_uring_cqe *cqe, const ProbeStatus &status) {
    const std::uint64_t user_data = io_uring_cqe_get_data64(cqe);
    if (user_data == kAcceptTag) {
      handle_accept(cqe, status);
    } else if ((user_data & kSendTag) != 0) {
      handle_send(cqe);
    } else if ((user_data & kWriteTag) != 0) {
      handle_writable(cqe);
    } else {
      SPDLOG_DEBUG("unexpected IPC io_uring completion user_data={:#x}",
                   user_data);
    }
  }

  void handle_accept(struct io_uring_cqe *cqe, const ProbeStatus &status) {
    accept_pending_ = false;
    const int fd = cqe->res;
    if (fd >= 0) {
      Connection connection;
      connection.fd = fd;
      (void)enqueue_frame(connection, make_status_message(status), true);

      for (auto *reader : readers_) {
        const auto source = static_cast<std::size_t>(reader->source());
        if (source >= connection.cutoffs.size()) {
          continue;
        }
        auto backlog = reader->backlog(reader->recent_capacity());
        connection.cutoffs[source] = backlog.cutoff;
        for (const auto &record : backlog.lines) {
          (void)enqueue_frame(connection, make_log_message(record), false);
        }
      }

      clients_.push_back(std::move(connection));
      if (!arm_send(clients_.back())) {
        drop_client(fd);
      } else {
        SPDLOG_DEBUG("dashboard connected (fd={}, clients={})", fd,
                     clients_.size());
      }
    } else if (fd != -ECANCELED && fd != -EINTR) {
      SPDLOG_DEBUG("accept failed: {}", errno_text(-fd));
    }

    if (!arm_accept()) {
      spdlog::error("cannot re-arm IPC accept request");
    }
  }

  void handle_send(struct io_uring_cqe *cqe) {
    const auto user_data = io_uring_cqe_get_data64(cqe);
    const int fd =
        static_cast<int>(user_data & ~(kAcceptTag | kSendTag | kWriteTag));
    auto found = find_client(fd);
    if (found == clients_.end()) {
      return;
    }

    found->send_pending = false;
    if (found->outgoing.empty()) {
      drop_client(fd);
      return;
    }

    const auto expected =
        static_cast<ssize_t>(message_size(found->outgoing.front()));
    if (cqe->res == expected) {
      found->outgoing.pop_front();
      if (!arm_send(*found)) {
        drop_client(fd);
      }
      return;
    }

    if (cqe->res == -EINTR) {
      if (!arm_send(*found)) {
        drop_client(fd);
      }
      return;
    }
    if (cqe->res == -EAGAIN || cqe->res == -EWOULDBLOCK) {
      if (!arm_writable(*found)) {
        drop_client(fd);
      }
      return;
    }

    if (cqe->res < 0) {
      SPDLOG_DEBUG("send to fd={} failed: {}", fd,
                   errno_text(static_cast<int>(-cqe->res)));
    } else {
      SPDLOG_DEBUG("short seqpacket send to fd={}: {} of {} bytes", fd,
                   cqe->res, expected);
    }
    drop_client(fd);
  }

  void handle_writable(struct io_uring_cqe *cqe) {
    const auto user_data = io_uring_cqe_get_data64(cqe);
    const int fd =
        static_cast<int>(user_data & ~(kAcceptTag | kSendTag | kWriteTag));
    auto found = find_client(fd);
    if (found == clients_.end()) {
      return;
    }

    found->write_wait_pending = false;
    if (cqe->res < 0 || (cqe->res & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      SPDLOG_DEBUG("POLLOUT wait for fd={} failed: {}", fd,
                   cqe->res < 0 ? errno_text(static_cast<int>(-cqe->res))
                                : std::string{"socket hangup"});
      drop_client(fd);
      return;
    }
    if (!arm_send(*found)) {
      drop_client(fd);
    }
  }

  [[nodiscard]] std::list<Connection>::iterator find_client(int fd) {
    return std::find_if(
        clients_.begin(), clients_.end(),
        [fd](const Connection &client) { return client.fd == fd; });
  }

  void drop_client(int fd) {
    const auto found = find_client(fd);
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
  std::vector<opsd::LogReaderInterface *> readers_;
  std::list<Connection> clients_;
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

/// Runs probes on one persistent worker so ICMP and D-Bus latency cannot block
/// the IPC ring or either log-reader ring.
class ProbeWorker {
public:
  explicit ProbeWorker(opsd::Prober &prober)
      : prober_{prober}, thread_{&ProbeWorker::run, this} {}

  ~ProbeWorker() { stop(); }

  ProbeWorker(const ProbeWorker &) = delete;
  ProbeWorker &operator=(const ProbeWorker &) = delete;

  [[nodiscard]] bool request() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_ || requested_ || working_ || result_ready_) {
      return false;
    }
    requested_ = true;
    condition_.notify_one();
    return true;
  }

  [[nodiscard]] bool take_result(ProbeStatus &status) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!result_ready_) {
      return false;
    }
    status = result_;
    result_ready_ = false;
    return true;
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      running_ = false;
    }
    condition_.notify_all();
    if (thread_.joinable()) {
      thread_.join();
    }
  }

private:
  void run() {
    for (;;) {
      {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [this] { return !running_ || requested_; });
        if (!running_) {
          return;
        }
        requested_ = false;
        working_ = true;
      }

      ProbeStatus result;
      try {
        result = prober_.probe_all();
      } catch (const std::exception &error) {
        SPDLOG_ERROR("probe worker failed: {}", error.what());
      } catch (...) {
        SPDLOG_ERROR("probe worker failed with an unknown exception");
      }

      {
        std::lock_guard<std::mutex> lock(mutex_);
        result_ = result;
        result_ready_ = true;
        working_ = false;
      }
    }
  }

  opsd::Prober &prober_;
  std::mutex mutex_;
  std::condition_variable condition_;
  bool running_{true};
  bool requested_{false};
  bool working_{false};
  bool result_ready_{false};
  ProbeStatus result_{};
  std::thread thread_;
};

} // namespace

int main(int argc, char **argv) {
  spdlog::set_default_logger(spdlog::stderr_color_mt(kProgram));
  spdlog::set_level(SPDLOG_DEFAULT_LEVEL);
  spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");

  // Load default options from config file first
  Options options = load_options_from_config();

  // Parse CLI options, which override config file values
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

  opsd::JournalReader journal(options.journal_recent_capacity,
                              options.journal_pending_capacity);
  opsd::DmesgReader dmesg(options.journal_recent_capacity,
                          options.journal_pending_capacity);
  std::vector<opsd::LogReaderInterface *> readers = {&journal, &dmesg};

  journal.start();
  dmesg.start();

  Server server(readers);
  if (!server.start()) {
    journal.stop();
    dmesg.stop();
    return 1;
  }

  ProbeWorker probe_worker(prober);

  ProbeStatus status;
  ProbeStatus previous;
  bool probe_in_flight = false;
  auto next_probe = std::chrono::steady_clock::now();

  while (g_running != 0) {
    // Drain each independent bounded reader queue fairly. The IPC ring owns
    // all socket sends; producer threads only hand off complete log records.
    for (auto *reader : readers) {
      LogPayload record;
      for (std::size_t drained = 0;
           drained < kLogBatchSize && reader->try_pop_pending(record);
           ++drained) {
        server.broadcast_log(record);
      }
    }

    ProbeStatus completed;
    if (probe_worker.take_result(completed)) {
      previous = status;
      status = completed;
      probe_in_flight = false;
      log_transitions(previous, status);
      SPDLOG_DEBUG("probe cycle complete: seq={} clients={}", status.sequence,
                   server.clients());
      server.broadcast(status);
      next_probe = std::chrono::steady_clock::now() + options.interval;
    }

    const auto now = std::chrono::steady_clock::now();
    if (!probe_in_flight && now >= next_probe) {
      probe_in_flight = probe_worker.request();
    }

    // Keep the IPC event loop responsive while probes run. When idle, wake at
    // least every kMaxEventWaitMs to drain both producer queues.
    std::int64_t wait_ms = kMaxEventWaitMs;
    if (!probe_in_flight) {
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(next_probe -
                                                                now);
      wait_ms = std::clamp<std::int64_t>(remaining.count(), 0, kMaxEventWaitMs);
    }
    server.process_events(status, wait_ms);
  }

  probe_worker.stop();
  journal.stop();
  dmesg.stop();
  return 0;
}
