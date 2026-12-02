#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>

namespace opsd {

/// Probe outcome as rendered by the dashboard.
enum class Status : std::uint8_t { Ok = 0, Bad = 1 };

[[nodiscard]] constexpr std::string_view to_string(Status status) noexcept {
  return status == Status::Ok ? std::string_view{"OK"}
                              : std::string_view{"BAD"};
}

/// Dashboard rows, in display order.  The enum value is the array index.
enum class Probe : std::uint8_t {
  Internet = 0,
  Gateway,
  Dhcp,
  Dns,
  Database,
  Network,
  Bgp,
  Ntp,
  Adblock,
  Firewall,
  Count,
};

inline constexpr std::size_t kProbeCount =
    static_cast<std::size_t>(Probe::Count);

inline constexpr std::array<const char *, kProbeCount> kProbeLabels{{
    "INTERNET(1)",
    "GATEWAY(2)",
    "DHCP(3)",
    "DNS(4)",
    "DATABASE(5)",
    "NETWORK(6)",
    "BGP(7)",
    "NTP(8)",
    "ADBLOCK(9)",
    "FIREWALL(10)",
}};

[[nodiscard]] constexpr std::array<Status, kProbeCount> all_bad() noexcept {
  std::array<Status, kProbeCount> values{};
  for (auto &value : values) {
    value = Status::Bad;
  }
  return values;
}

/// General status of one complete probe cycle.
///
/// This is the structure exchanged by the probe daemon and the dashboard.  It
/// is trivially copyable and has a fixed size, so it can be sent over an
/// abstract Unix socket without serialization or temporary files.
struct ProbeStatus {
  std::array<Status, kProbeCount> services{all_bad()};
  std::uint64_t sequence{0};
  std::uint64_t timestamp_ns{0};

  [[nodiscard]] constexpr Status &operator[](Probe probe) noexcept {
    return services[static_cast<std::size_t>(probe)];
  }
  [[nodiscard]] constexpr const Status &operator[](Probe probe) const noexcept {
    return services[static_cast<std::size_t>(probe)];
  }
  [[nodiscard]] constexpr Status &operator[](std::size_t index) noexcept {
    return services[index];
  }
  [[nodiscard]] constexpr const Status &
  operator[](std::size_t index) const noexcept {
    return services[index];
  }
};

static_assert(std::is_trivially_copyable_v<ProbeStatus>);

/// Static mapping between a dashboard row and its systemd unit.
struct ServiceDefinition {
  Probe probe;
  std::string_view unit;
};

/// Order and aliases must stay in sync with the dashboard legend.
inline constexpr std::array<ServiceDefinition, 7> kSystemdServices{{
    {Probe::Dhcp, "kea-dhcp4.service"},
    {Probe::Dns, "pdns.service"},
    {Probe::Database, "mariadb.service"},
    {Probe::Network, "NetworkManager.service"},
    {Probe::Bgp, "bird.service"},
    {Probe::Ntp, "systemd-timesyncd.service"},
    {Probe::Adblock, "dnsmasq.service"},
}};

/// Runtime configuration for Prober.
struct Config {
  std::string internet_target{"1.1.1.1"};
  std::string uplink_interface{"enxe0"};
  std::string bond_interface{"bond0"};
  std::string ufw_config{"/etc/ufw/ufw.conf"};
  std::chrono::milliseconds icmp_timeout{3000};
};

/// Native Linux service prober.
///
/// Backends:
/// - ICMP echo through an unprivileged ping socket, falling back to a raw
///   socket (CAP_NET_RAW).
/// - Interface state and IPv4 presence through rtnetlink.
/// - systemd unit state through the system bus (sd-bus).
/// - UFW state through its configuration file (the same source `ufw status`
///   consults).
class Prober {
public:
  explicit Prober(Config config = {});
  ~Prober();

  Prober(const Prober &) = delete;
  Prober &operator=(const Prober &) = delete;
  Prober(Prober &&) noexcept;
  Prober &operator=(Prober &&) noexcept;

  /// Run every probe and return the aggregate status.
  [[nodiscard]] ProbeStatus probe_all();

private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace opsd
