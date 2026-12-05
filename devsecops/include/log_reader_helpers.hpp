#pragma once

#include "opsd_ipc.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <string>

#include <spdlog/spdlog.h>
#include <sys/sysinfo.h>
#include <systemd/sd-journal.h>

namespace opsd {

/// Convert an errno value to a human-readable string.
[[nodiscard]] [[maybe_unused]] inline std::string errno_text(int error) {
  return std::error_code{error, std::generic_category()}.message();
}

/// Read a journal field, stripping the "FIELD=" prefix.  Returns an empty
/// string when the field is absent or unreadable.
[[nodiscard]] inline std::string field_value(sd_journal *journal,
                                             const char *field) {
  const void *raw = nullptr;
  std::size_t length = 0;
  if (sd_journal_get_data(journal, field, &raw, &length) < 0) {
    return {};
  }

  const std::size_t field_length = std::strlen(field);
  if (length <= field_length ||
      static_cast<const char *>(raw)[field_length] != '=') {
    return {};
  }

  return std::string(static_cast<const char *>(raw) + field_length + 1,
                     length - field_length - 1);
}

/// Replace control characters so one log entry stays on one GUI row.
inline void sanitize(std::string &text) {
  for (char &value : text) {
    const auto byte = static_cast<unsigned char>(value);
    if (byte < 0x20 || byte == 0x7f) {
      value = ' ';
    }
  }
}

/// Put the read cursor on the newest existing entry so that sd_journal_next()
/// returns only entries appended from now on.
///
/// @return false when the journal could not be read and must be reopened.
[[nodiscard]] inline bool anchor_at_tail(sd_journal *journal) {
  sd_journal_seek_tail(journal);

  const int moved = sd_journal_previous(journal);
  if (moved < 0) {
    return false;
  }
  if (moved == 0) {
    // Empty journal: there is no entry to anchor on.  Follow from the head
    // instead, so the first entry ever written is delivered, not skipped.
    sd_journal_seek_head(journal);
  }
  return true;
}

/// Format a microsecond-since-epoch value as a local "MMM DD HH:MM:SS"
/// timestamp, NUL-terminated within @p timestamp (size 32).
inline void format_timestamp(std::uint64_t realtime_usec, char timestamp[32]) {
  const auto seconds = static_cast<std::time_t>(realtime_usec / 1000000ULL);
  struct tm local_time{};
  localtime_r(&seconds, &local_time);
  std::strftime(timestamp, 32, "%b %d %H:%M:%S", &local_time);
}

/// Format a log line into the LogPayload structure.
/// @param timestamp_str  formatted timestamp like "Jan 01 12:34:56"
/// @param identifier     service/kernel identifier
/// @param pid            optional process ID
/// @param message        sanitized message text
/// @return true if record was written
[[nodiscard]] inline bool format_log_line(const char *timestamp_str,
                                          const std::string &identifier,
                                          const std::string &pid,
                                          const std::string &message,
                                          LogPayload &record) {
  std::string line;
  line.reserve(kLogLineCapacity + 32);
  line += timestamp_str;
  line += ' ';
  line += identifier;
  if (!pid.empty()) {
    line += '[';
    line += pid;
    line += ']';
  }
  line += ": ";
  line += message;

  if (line.size() >= kLogLineCapacity) {
    line.resize(kLogLineCapacity - 4);
    line += "...";
  }

  std::memcpy(record.text.data(), line.data(), line.size());
  record.text[line.size()] = '\0';
  return true;
}

/// Parse one record from Linux /dev/kmsg. The wire format is
/// "priority,sequence,monotonic-usec,flags;message\n".
[[nodiscard]] inline bool make_kmsg_record(std::string_view raw,
                                           LogPayload &record) {
  const auto separator = raw.find(';');
  if (separator == std::string_view::npos) {
    return false;
  }

  const auto header = raw.substr(0, separator);
  std::size_t field_start = 0;
  std::uint64_t kernel_sequence = 0;
  std::uint64_t monotonic_usec = 0;
  for (unsigned field = 0; field < 4; ++field) {
    const auto comma = header.find(',', field_start);
    const auto field_end =
        comma == std::string_view::npos ? header.size() : comma;
    if (field == 1 || field == 2) {
      const auto value = header.substr(field_start, field_end - field_start);
      auto &target = field == 1 ? kernel_sequence : monotonic_usec;
      const auto parsed =
          std::from_chars(value.data(), value.data() + value.size(), target);
      if (parsed.ec != std::errc{} ||
          parsed.ptr != value.data() + value.size()) {
        return false;
      }
    }
    if (field < 3 && comma == std::string_view::npos) {
      return false;
    }
    field_start = field_end + 1;
  }

  auto message_view = raw.substr(separator + 1);
  while (!message_view.empty() &&
         (message_view.back() == '\n' || message_view.back() == '\r' ||
          message_view.back() == '\0')) {
    message_view.remove_suffix(1);
  }
  if (message_view.empty()) {
    return false;
  }

  record.sequence = kernel_sequence;
  std::string message{message_view};
  sanitize(message);

  struct sysinfo info{};
  std::time_t boot_seconds = std::time(nullptr);
  if (sysinfo(&info) == 0 && info.uptime > 0) {
    boot_seconds -= info.uptime;
  }
  const auto entry_seconds =
      boot_seconds + static_cast<std::time_t>(monotonic_usec / 1000000ULL);

  char timestamp[32] = {};
  format_timestamp(static_cast<std::uint64_t>(entry_seconds) * 1000000ULL,
                   timestamp);
  return format_log_line(timestamp, "kernel", "", message, record);
}

inline bool make_record(sd_journal *journal, LogPayload &record) {
  std::string message = field_value(journal, "MESSAGE");
  if (message.empty()) {
    return false;
  }

  std::uint64_t realtime_usec = 0;
  if (sd_journal_get_realtime_usec(journal, &realtime_usec) < 0 ||
      realtime_usec == 0) {
    realtime_usec = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
  }

  char timestamp[32] = {};
  format_timestamp(realtime_usec, timestamp);

  std::string identifier = field_value(journal, "SYSLOG_IDENTIFIER");
  if (identifier.empty()) {
    identifier = field_value(journal, "_COMM");
  }
  if (identifier.empty()) {
    identifier = "journal";
  }

  const std::string pid = field_value(journal, "_PID");

  sanitize(identifier);
  sanitize(message);

  return format_log_line(timestamp, identifier, pid, message, record);
}

/// Sleep for @p total in short slices so shutdown does not have to wait for
/// the entire backoff interval.
inline bool sleep_while_running(const std::atomic<bool> &running,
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
        std::chrono::milliseconds{remaining < 500 ? remaining : 500});
  }
  return false;
}

/// Extract the message part from a dmesg line and format it for the dashboard.
/// Input: "[12345.678901] message" or "[Thu Dec  3 14:00:00 2026] message"
/// Output: "Jan 01 00:00:00 kernel: message"
[[nodiscard]] inline bool make_dmesg_record(const std::string &raw_line,
                                            LogPayload &record) {
  const auto close = raw_line.find(']');
  if (close == std::string::npos || close < 1) {
    return false;
  }

  std::string ts_str = raw_line.substr(1, static_cast<size_t>(close - 1));
  const std::size_t ts_start = ts_str.find_first_not_of(" \t");
  if (ts_start == std::string::npos) {
    return false;
  }
  ts_str = ts_str.substr(ts_start);

  std::string message = raw_line.substr(static_cast<size_t>(close + 1));
  const std::size_t start = message.find_first_not_of(" \t");
  if (start == std::string::npos) {
    return false;
  }
  message = message.substr(start);

  sanitize(message);

  char timestamp[32] = {};

  if (!ts_str.empty()) {
    // Numeric boot-relative timestamp: "12345.678901" (seconds.microseconds)
    if (std::isdigit(static_cast<unsigned char>(ts_str[0]))) {
      double seconds_double = 0.0;
      try {
        seconds_double = std::stod(ts_str);
      } catch (...) {
        seconds_double = 0.0;
      }

      struct sysinfo si{};
      std::time_t boot_seconds = std::time(nullptr);
      if (sysinfo(&si) == 0 && si.uptime > 0) {
        boot_seconds -= si.uptime;
      }
      const std::time_t entry_seconds = static_cast<std::time_t>(
          static_cast<double>(boot_seconds) + seconds_double);

      format_timestamp(static_cast<std::uint64_t>(entry_seconds) * 1000000ULL,
                       timestamp);
    } else {
      // Already human-readable (ctime format): "Thu Dec  3 14:00:00 2026"
      std::strncpy(timestamp, ts_str.c_str(), 31);
      timestamp[31] = '\0';
    }
  }

  // Fallback to current time
  if (timestamp[0] == '\0') {
    const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    format_timestamp(now_us, timestamp);
  }

  return format_log_line(timestamp, "kernel", "", message, record);
}

} // namespace opsd