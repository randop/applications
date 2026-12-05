#pragma once

#include "opsd_service.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>

#include <sys/socket.h>
#include <sys/un.h>

namespace opsd {

/// Abstract Unix socket used by the probe daemon.  Names beginning with a NUL
/// byte live in the kernel's abstract namespace, so there is no socket file to
/// read, clean up, or expose to the kiosk user.
inline constexpr std::string_view kProbeSocketName{"opsd"};

/// Maximum log line length carried by one LogPayload, including the
/// terminating NUL byte.
inline constexpr std::size_t kLogLineCapacity = 240;

/// Every datagram on the socket starts with this header.  SOCK_SEQPACKET keeps
/// message boundaries, so the receiver can validate the declared length before
/// interpreting the payload.
enum class MessageType : std::uint32_t {
  Status = 1,
  Log = 2,
};

/// Log readers maintain independent sequence spaces. The source is carried
/// over IPC so consumers can reject duplicates without comparing unrelated
/// journal and kernel records.
enum class LogSource : std::uint32_t {
  Journal = 0,
  Dmesg = 1,
};
inline constexpr std::size_t kLogSourceCount =
    static_cast<std::size_t>(LogSource::Dmesg) + 1;

struct MessageHeader {
  MessageType type{MessageType::Status};
  std::uint32_t length{0};
};

struct LogPayload {
  std::uint64_t sequence{0};
  LogSource source{LogSource::Journal};
  std::uint32_t reserved{0}; // Keep the wire payload size 8-byte aligned.
  std::array<char, kLogLineCapacity> text{};
};

static_assert(sizeof(LogPayload) == sizeof(std::uint64_t) +
                                        2 * sizeof(std::uint32_t) +
                                        kLogLineCapacity);

inline constexpr std::size_t kMaxMessagePayload = sizeof(ProbeStatus) >
                                                          sizeof(LogPayload)
                                                      ? sizeof(ProbeStatus)
                                                      : sizeof(LogPayload);

/// Generic wire message.  Payload bytes are interpreted according to
/// MessageHeader::type and MessageHeader::length.
struct alignas(8) Message {
  MessageHeader header{};
  std::array<std::byte, kMaxMessagePayload> payload{};
};

static_assert(std::is_trivially_copyable_v<Message>);

[[nodiscard]] inline std::size_t message_size(const Message &message) noexcept {
  return sizeof(MessageHeader) + message.header.length;
}

[[nodiscard]] inline Message
make_status_message(const ProbeStatus &status) noexcept {
  Message message{};
  message.header = {MessageType::Status,
                    static_cast<std::uint32_t>(sizeof(status))};
  std::memcpy(message.payload.data(), &status, sizeof(status));
  return message;
}

[[nodiscard]] inline Message make_log_message(const LogPayload &log) noexcept {
  Message message{};
  message.header = {MessageType::Log, static_cast<std::uint32_t>(sizeof(log))};
  std::memcpy(message.payload.data(), &log, sizeof(log));
  return message;
}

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