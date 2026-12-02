#pragma once

#include <cstddef>
#include <cstring>
#include <string_view>

#include <sys/socket.h>
#include <sys/un.h>

namespace opsd {

/// Abstract Unix socket used by the probe daemon.  Names beginning with a NUL
/// byte live in the kernel's abstract namespace, so there is no socket file to
/// read, clean up, or expose to the kiosk user.
inline constexpr std::string_view kProbeSocketName{"devsecops-opsd"};

/// Fill @p address with the daemon's abstract address.
///
/// @return the sockaddr length, or 0 when @p name does not fit.
[[nodiscard]] inline socklen_t
probe_socket_address(sockaddr_un &address,
                     std::string_view name = kProbeSocketName) noexcept {
  address = {};
  address.sun_family = AF_UNIX;
  if (name.empty() || name.size() >= sizeof(address.sun_path)) {
    return 0;
  }
  address.sun_path[0] = '\0';
  std::memcpy(address.sun_path + 1, name.data(), name.size());
  return static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 +
                                name.size());
}

} // namespace opsd
