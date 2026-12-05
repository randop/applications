#include "opsd_service.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <linux/if_addr.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/ip_icmp.h>
#include <optional>
#include <poll.h>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <system_error>
#include <systemd/sd-bus.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace opsd {
namespace {

// Values from <linux/if.h>.  That header cannot be included next to
// <net/if.h> because both declare struct ifmap with different layouts.
enum OperState : std::uint8_t {
  OperUnknown = 0,
  OperNotPresent = 1,
  OperDown = 2,
  OperLowerLayerDown = 3,
  OperTesting = 4,
  OperDormant = 5,
  OperUp = 6,
};

[[nodiscard]] std::string errno_message(int error) {
  return std::error_code{error, std::generic_category()}.message();
}

/// Internet checksum (RFC 1071) used for raw ICMP echo requests.
[[nodiscard]] std::uint16_t internet_checksum(const std::uint8_t *data,
                                              std::size_t length) noexcept {
  std::uint32_t sum = 0;
  while (length > 1) {
    sum += static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(data[0]) << 8) | data[1]);
    data += 2;
    length -= 2;
  }
  if (length != 0) {
    sum += static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[0]) << 8);
  }
  while ((sum >> 16) != 0) {
    sum = (sum & 0xffffU) + (sum >> 16);
  }
  return static_cast<std::uint16_t>(~sum);
}

/// ICMP echo probe.  Prefers an unprivileged ping socket and falls back to a
/// raw socket when the process has CAP_NET_RAW.
class IcmpProbe {
public:
  explicit IcmpProbe(std::chrono::milliseconds timeout) : timeout_(timeout) {}

  ~IcmpProbe() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  IcmpProbe(const IcmpProbe &) = delete;
  IcmpProbe &operator=(const IcmpProbe &) = delete;

  IcmpProbe(IcmpProbe &&) = delete;
  IcmpProbe &operator=(IcmpProbe &&) = delete;

  [[nodiscard]] bool ping(const std::string &target) {
    sockaddr_in address{};
    if (!resolve(target, address) || !ensure_socket()) {
      return false;
    }

    const auto sequence = ++sequence_;
    struct {
      icmphdr header;
      std::array<std::uint8_t, 16> payload;
    } packet{};

    packet.header.type = ICMP_ECHO;
    packet.header.code = 0;
    packet.header.un.echo.id =
        htons(raw_ ? static_cast<std::uint16_t>(::getpid() & 0xffff) : 0);
    packet.header.un.echo.sequence = htons(sequence);

    constexpr std::string_view kPayload{"opsd"};
    std::memcpy(packet.payload.data(), kPayload.data(), kPayload.size());
    packet.header.checksum =
        raw_
            ? internet_checksum(reinterpret_cast<const std::uint8_t *>(&packet),
                                sizeof(packet))
            : 0;

    const auto sent =
        ::sendto(fd_, &packet, sizeof(packet), 0,
                 reinterpret_cast<const sockaddr *>(&address), sizeof(address));
    if (sent != static_cast<ssize_t>(sizeof(packet))) {
      spdlog::debug("ICMP send to {} failed: {}", target, errno_message(errno));
      return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout_;
    alignas(std::max_align_t) std::array<std::uint8_t, 1500> reply{};

    while (true) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        spdlog::debug("ICMP echo to {} timed out", target);
        return false;
      }
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count();
      pollfd descriptor{fd_, POLLIN, 0};
      const int ready =
          ::poll(&descriptor, 1,
                 static_cast<int>(std::min<std::int64_t>(remaining, INT_MAX)));
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      if (ready == 0) {
        spdlog::debug("ICMP echo to {} timed out", target);
        return false;
      }
      if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        return false;
      }

      const auto received = ::recv(fd_, reply.data(), reply.size(), 0);
      if (received < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
          continue;
        }
        return false;
      }

      std::size_t offset = 0;
      if (raw_) {
        if (received < static_cast<ssize_t>(sizeof(iphdr))) {
          continue;
        }
        offset = static_cast<std::size_t>(reply[0] & 0x0fU) * 4U;
      }
      if (received < static_cast<ssize_t>(offset + sizeof(icmphdr))) {
        continue;
      }

      icmphdr header{};
      std::memcpy(&header, reply.data() + offset, sizeof(header));
      if (header.type != ICMP_ECHOREPLY ||
          ntohs(header.un.echo.sequence) != sequence) {
        continue;
      }
      if (raw_ && ntohs(header.un.echo.id) != (::getpid() & 0xffff)) {
        continue;
      }
      return true;
    }
  }

private:
  [[nodiscard]] bool resolve(const std::string &target,
                             sockaddr_in &address) const {
    address.sin_family = AF_INET;
    if (::inet_pton(AF_INET, target.c_str(), &address.sin_addr) == 1) {
      return true;
    }

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_ICMP;
    addrinfo *result = nullptr;
    if (::getaddrinfo(target.c_str(), nullptr, &hints, &result) != 0 ||
        result == nullptr || result->ai_addrlen != sizeof(sockaddr_in)) {
      if (result != nullptr) {
        ::freeaddrinfo(result);
      }
      spdlog::warn("cannot resolve ICMP target '{}'", target);
      return false;
    }
    std::memcpy(&address, result->ai_addr, sizeof(address));
    ::freeaddrinfo(result);
    return true;
  }

  [[nodiscard]] bool ensure_socket() {
    if (fd_ >= 0) {
      return true;
    }

    fd_ = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
                   IPPROTO_ICMP);
    if (fd_ >= 0) {
      raw_ = false;
      return true;
    }
    const int datagram_error = errno;

    fd_ = ::socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
                   IPPROTO_ICMP);
    if (fd_ >= 0) {
      raw_ = true;
      return true;
    }

    if (!warned_) {
      spdlog::warn("ICMP sockets unavailable (datagram: {}, raw: {}); "
                   "INTERNET probe will report BAD",
                   errno_message(datagram_error), errno_message(errno));
      warned_ = true;
    }
    return false;
  }

  std::chrono::milliseconds timeout_;
  int fd_{-1};
  bool raw_{false};
  bool warned_{false};
  std::uint16_t sequence_{0};
};

/// rtnetlink-backed interface probe.  The socket is kept open and reused.
class NetlinkProbe {
public:
  NetlinkProbe() {
    fd_ = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd_ < 0) {
      spdlog::warn("cannot open rtnetlink socket: {}", errno_message(errno));
      return;
    }

    sockaddr_nl local{};
    local.nl_family = AF_NETLINK;
    if (::bind(fd_, reinterpret_cast<const sockaddr *>(&local), sizeof(local)) <
        0) {
      spdlog::warn("cannot bind rtnetlink socket: {}", errno_message(errno));
      ::close(fd_);
      fd_ = -1;
      return;
    }

    timeval timeout{};
    timeout.tv_sec = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  }

  ~NetlinkProbe() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  NetlinkProbe(const NetlinkProbe &) = delete;
  NetlinkProbe &operator=(const NetlinkProbe &) = delete;

  NetlinkProbe(NetlinkProbe &&) = delete;
  NetlinkProbe &operator=(NetlinkProbe &&) = delete;

  /// IFLA_OPERSTATE of an interface, or nullopt when it cannot be queried.
  [[nodiscard]] std::optional<std::uint8_t> operstate(std::string_view name) {
    if (fd_ < 0) {
      return std::nullopt;
    }
    const auto index = interface_index(name);
    if (!index) {
      return std::nullopt;
    }

    struct {
      nlmsghdr header;
      ifinfomsg info;
    } request{};
    request.header.nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
    request.header.nlmsg_type = RTM_GETLINK;
    request.header.nlmsg_flags = NLM_F_REQUEST;
    request.header.nlmsg_seq = ++sequence_;
    request.info.ifi_family = AF_UNSPEC;
    request.info.ifi_index = static_cast<int>(*index);

    if (!send_request(request.header)) {
      return std::nullopt;
    }
    const auto sequence = request.header.nlmsg_seq;

    for (;;) {
      const auto received = ::recv(fd_, buffer_.data(), buffer_.size(), 0);
      if (received < 0) {
        spdlog::debug("rtnetlink link query failed: {}", errno_message(errno));
        return std::nullopt;
      }

      int remaining = static_cast<int>(received);
      for (auto *header = reinterpret_cast<nlmsghdr *>(buffer_.data());
           NLMSG_OK(header, remaining);
           header = NLMSG_NEXT(header, remaining)) {
        if (header->nlmsg_seq != sequence) {
          continue;
        }
        if (header->nlmsg_type == NLMSG_ERROR) {
          log_netlink_error(header);
          return std::nullopt;
        }
        if (header->nlmsg_type != RTM_NEWLINK ||
            header->nlmsg_len < NLMSG_LENGTH(sizeof(ifinfomsg))) {
          continue;
        }

        auto *info = static_cast<ifinfomsg *>(NLMSG_DATA(header));
        int attributes_length = static_cast<int>(header->nlmsg_len) -
                                NLMSG_LENGTH(sizeof(ifinfomsg));
        for (auto *attribute = IFLA_RTA(info);
             RTA_OK(attribute, attributes_length);
             attribute = RTA_NEXT(attribute, attributes_length)) {
          if (attribute->rta_type == IFLA_OPERSTATE &&
              RTA_PAYLOAD(attribute) >= sizeof(std::uint8_t)) {
            std::uint8_t state = OperUnknown;
            std::memcpy(&state, RTA_DATA(attribute), sizeof(state));
            return state;
          }
        }
        return std::nullopt;
      }
    }
  }

  /// True when the interface currently has an IPv4 address assigned.
  [[nodiscard]] std::optional<bool> has_ipv4(std::string_view name) {
    if (fd_ < 0) {
      return std::nullopt;
    }
    const auto index = interface_index(name);
    if (!index) {
      return std::nullopt;
    }

    struct {
      nlmsghdr header;
      ifaddrmsg info;
    } request{};
    request.header.nlmsg_len = NLMSG_LENGTH(sizeof(ifaddrmsg));
    request.header.nlmsg_type = RTM_GETADDR;
    request.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    request.header.nlmsg_seq = ++sequence_;
    request.info.ifa_family = AF_INET;

    if (!send_request(request.header)) {
      return std::nullopt;
    }
    const auto sequence = request.header.nlmsg_seq;
    bool found = false;

    for (;;) {
      const auto received = ::recv(fd_, buffer_.data(), buffer_.size(), 0);
      if (received < 0) {
        spdlog::debug("rtnetlink address query failed: {}",
                      errno_message(errno));
        return std::nullopt;
      }

      bool complete = false;
      int remaining = static_cast<int>(received);
      for (auto *header = reinterpret_cast<nlmsghdr *>(buffer_.data());
           NLMSG_OK(header, remaining);
           header = NLMSG_NEXT(header, remaining)) {
        if (header->nlmsg_seq != sequence) {
          continue;
        }
        if (header->nlmsg_type == NLMSG_DONE) {
          complete = true;
          break;
        }
        if (header->nlmsg_type == NLMSG_ERROR) {
          log_netlink_error(header);
          return std::nullopt;
        }
        if (header->nlmsg_type != RTM_NEWADDR ||
            header->nlmsg_len < NLMSG_LENGTH(sizeof(ifaddrmsg))) {
          continue;
        }

        const auto *info = static_cast<const ifaddrmsg *>(NLMSG_DATA(header));
        if (info->ifa_family == AF_INET && info->ifa_index == *index) {
          found = true;
        }
      }
      if (complete) {
        return found;
      }
    }
  }

private:
  [[nodiscard]] std::optional<unsigned> interface_index(std::string_view name) {
    // Resolve on every query: an interface can be removed and re-enumerated
    // (e.g. a USB NIC replug) with a different index while opsd keeps running.
    const std::string key{name};
    const unsigned index = ::if_nametoindex(key.c_str());
    if (index == 0) {
      return std::nullopt;
    }
    return index;
  }

  [[nodiscard]] bool send_request(nlmsghdr &header) {
    if (fd_ < 0) {
      return false;
    }
    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;
    const auto sent =
        ::sendto(fd_, &header, header.nlmsg_len, 0,
                 reinterpret_cast<const sockaddr *>(&kernel), sizeof(kernel));
    if (sent < 0 || static_cast<std::size_t>(sent) != header.nlmsg_len) {
      spdlog::debug("rtnetlink send failed: {}", errno_message(errno));
      return false;
    }
    return true;
  }

  static void log_netlink_error(const nlmsghdr *header) {
    if (header->nlmsg_len < NLMSG_LENGTH(sizeof(nlmsgerr))) {
      return;
    }
    const auto *error = static_cast<const nlmsgerr *>(NLMSG_DATA(header));
    if (error->error != 0) {
      spdlog::debug("rtnetlink request rejected: {}",
                    errno_message(-error->error));
    }
  }

  int fd_{-1};
  std::uint32_t sequence_{0};
  // 16KB is sufficient for rtnetlink dumps on a typical router
  // (vs 64KB default) — saves 48KB RAM per NetlinkProbe instance.
  alignas(std::max_align_t) std::array<std::uint8_t, 16384> buffer_{};
};

/// systemd unit state through the system bus.  A single ListUnits call per
/// refresh is cheaper than one D-Bus round trip per unit and gives us every
/// label in the dashboard at once.  Only the handful of watched units are
/// retained, so there are no per-unit heap allocations on the hot path.
class SystemdProbe {
public:
  SystemdProbe() {
    for (std::size_t i = 0; i < states_.size(); ++i) {
      states_[i].unit = kSystemdServices[i].unit;
    }
  }

  ~SystemdProbe() {
    if (bus_ != nullptr) {
      sd_bus_unref(bus_);
    }
  }

  SystemdProbe(const SystemdProbe &) = delete;
  SystemdProbe &operator=(const SystemdProbe &) = delete;

  SystemdProbe(SystemdProbe &&) = delete;
  SystemdProbe &operator=(SystemdProbe &&) = delete;

  void refresh() {
    for (int attempt = 0; attempt < 2; ++attempt) {
      if (!ensure_bus()) {
        return;
      }
      if (fetch_units()) {
        return;
      }
      sd_bus_unref(bus_);
      bus_ = nullptr;
    }
  }

  [[nodiscard]] Status status(std::string_view unit) const {
    // Linear scan over <=7 entries: faster than a hash lookup and allocation
    // free.
    for (const auto &entry : states_) {
      if (entry.unit == unit) {
        return entry.active ? Status::Ok : Status::Bad;
      }
    }
    return Status::Bad;
  }

private:
  struct UnitState {
    std::string_view unit; // points into static kSystemdServices storage
    bool active{false};
  };

  [[nodiscard]] bool ensure_bus() {
    if (bus_ != nullptr) {
      const int open = sd_bus_is_open(bus_);
      if (open > 0) {
        return true;
      }
      sd_bus_unref(bus_);
      bus_ = nullptr;
    }

    const int result = sd_bus_open_system(&bus_);
    if (result < 0) {
      bus_ = nullptr;
      if (!warned_) {
        spdlog::warn("cannot connect to the system bus: {}; systemd probes "
                     "will report BAD",
                     errno_message(-result));
        warned_ = true;
      }
      return false;
    }
    return true;
  }

  [[nodiscard]] bool fetch_units() {
    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = nullptr;
    int result = sd_bus_call_method(bus_, "org.freedesktop.systemd1",
                                    "/org/freedesktop/systemd1",
                                    "org.freedesktop.systemd1.Manager",
                                    "ListUnits", &error, &reply, nullptr);
    if (result < 0) {
      spdlog::debug("ListUnits failed: {}", error.message != nullptr
                                                ? error.message
                                                : errno_message(-result));
      sd_bus_error_free(&error);
      return false;
    }

    result = sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY,
                                            "(ssssssouso)");
    if (result < 0) {
      sd_bus_message_unref(reply);
      sd_bus_error_free(&error);
      return false;
    }

    // Reset all watched units to inactive; only those present in the reply
    // and active will be marked OK.
    for (auto &entry : states_) {
      entry.active = false;
    }

    for (;;) {
      const char *name = nullptr;
      const char *description = nullptr;
      const char *load_state = nullptr;
      const char *active_state = nullptr;
      const char *sub_state = nullptr;
      const char *following = nullptr;
      const char *unit_path = nullptr;
      std::uint32_t job_id = 0;
      const char *job_type = nullptr;
      const char *job_path = nullptr;

      result = sd_bus_message_read(reply, "(ssssssouso)", &name, &description,
                                   &load_state, &active_state, &sub_state,
                                   &following, &unit_path, &job_id, &job_type,
                                   &job_path);
      if (result < 0) {
        spdlog::debug("cannot parse ListUnits reply");
        sd_bus_message_unref(reply);
        sd_bus_error_free(&error);
        return false;
      }
      if (result == 0) {
        break;
      }

      const bool active = std::strcmp(active_state, "active") == 0 ||
                          std::strcmp(active_state, "reloading") == 0;
      if (!active) {
        continue; // only record active watched units
      }
      // Update only the watched unit that matches, no allocation.
      for (auto &entry : states_) {
        if (entry.unit == name) {
          entry.active = true;
          break;
        }
      }
    }

    sd_bus_message_exit_container(reply);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&error);
    return true;
  }

  sd_bus *bus_{nullptr};
  std::array<UnitState, kSystemdServices.size()> states_{};
  bool warned_{false};
};

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t' ||
                            value.front() == '\r')) {
    value.remove_prefix(1);
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                            value.back() == '\r')) {
    value.remove_suffix(1);
  }
  return value;
}

/// Case-insensitive compare of two small strings, no allocation.
[[nodiscard]] bool iequals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

/// UFW records whether the firewall is enabled in ufw.conf; this is the same
/// state `ufw status` reports.  Rules live in netfilter and checking them
/// would require CAP_NET_ADMIN without changing the answer.
[[nodiscard]] bool ufw_enabled(const std::string &path) {
  std::ifstream input(path);
  if (!input.is_open()) {
    return false;
  }

  std::string line;
  while (std::getline(input, line)) {
    const auto stripped = trim(line);
    if (stripped.empty() || stripped.front() == '#') {
      continue;
    }
    const auto separator = stripped.find('=');
    if (separator == std::string_view::npos) {
      continue;
    }
    if (trim(stripped.substr(0, separator)) != "ENABLED") {
      continue;
    }

    const auto value = trim(stripped.substr(separator + 1));
    return iequals(value, "yes") || iequals(value, "true") || value == "1";
  }
  return false;
}

} // namespace

class Prober::Impl {
public:
  explicit Impl(Config config)
      : config_(std::move(config)), icmp_(config_.icmp_timeout) {}

  [[nodiscard]] ProbeStatus probe_all() {
    ProbeStatus status;
    status.sequence = ++sequence_;
    status.timestamp_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());

    status[Probe::Internet] =
        icmp_.ping(config_.internet_target) ? Status::Ok : Status::Bad;
    status[Probe::Gateway] = gateway_status();

    systemd_.refresh();
    for (const auto &service : kSystemdServices) {
      Status value = systemd_.status(service.unit);
      if (service.probe == Probe::Network) {
        const auto bond = netlink_.operstate(config_.bond_interface);
        if (!bond || *bond != OperUp) {
          value = Status::Bad;
        }
      }
      status[service.probe] = value;
    }

    status[Probe::Firewall] =
        ufw_enabled(config_.ufw_config) ? Status::Ok : Status::Bad;
    return status;
  }

private:
  /// Mirrors the legacy script: the WAN link must have kernel operstate
  /// "unknown" and at least one IPv4 address.
  [[nodiscard]] Status gateway_status() {
    const auto state = netlink_.operstate(config_.uplink_interface);
    if (!state || *state != OperUnknown) {
      SPDLOG_DEBUG("gateway: {} operstate={} (not UNKNOWN)",
                   config_.uplink_interface,
                   state ? std::to_string(*state) : "unavailable");
      return Status::Bad;
    }
    const auto address = netlink_.has_ipv4(config_.uplink_interface);
    SPDLOG_DEBUG("gateway: {} operstate=UNKNOWN ipv4={}",
                 config_.uplink_interface,
                 address ? (*address ? "yes" : "no") : "unavailable");
    return address.value_or(false) ? Status::Ok : Status::Bad;
  }

  Config config_;
  IcmpProbe icmp_;
  NetlinkProbe netlink_;
  SystemdProbe systemd_;
  std::uint64_t sequence_{0};
};

Prober::Prober(Config config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

Prober::~Prober() = default;

Prober::Prober(Prober &&) noexcept = default;

Prober &Prober::operator=(Prober &&) noexcept = default;

ProbeStatus Prober::probe_all() { return impl_->probe_all(); }

} // namespace opsd
