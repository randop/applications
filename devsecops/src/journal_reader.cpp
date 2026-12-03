#include "config.h"

#include "journal_reader.hpp"

#include <spdlog/spdlog.h>
#include <systemd/sd-journal.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <string>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace opsd {
namespace {

[[maybe_unused, nodiscard]] std::string errno_text(int error) {
  return std::error_code{error, std::generic_category()}.message();
}

/// Read a journal field, stripping the "FIELD=" prefix.  Returns an empty
/// string when the field is absent or unreadable.
[[nodiscard]] std::string field_value(sd_journal *journal, const char *field) {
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

/// Replace control characters so one journal entry stays on one GUI row.
void sanitize(std::string &text) {
  for (char &value : text) {
    const auto byte = static_cast<unsigned char>(value);
    if (byte < 0x20 || byte == 0x7f) {
      value = ' ';
    }
  }
}

// Put the read cursor on the newest existing entry so that sd_journal_next()
// returns only entries appended from now on.
//
// sd_journal_seek_tail() alone is not enough: it merely records a pending
// seek, and until sd_journal_previous()/sd_journal_next() resolves it the
// journal has no concrete position.  In that state sd_journal_wait() keeps
// reporting SD_JOURNAL_APPEND but sd_journal_next() never returns the new
// entries, so the follower silently stalls.  Stepping back once pins the
// cursor on the current last entry.
//
// @return false when the journal could not be read and must be reopened.
[[nodiscard]] bool anchor_at_tail(sd_journal *journal) {
  sd_journal_seek_tail(journal);

  const int moved = sd_journal_previous(journal);
  if (moved < 0) {
    SPDLOG_DEBUG("cannot anchor at journal tail: {}", errno_text(-moved));
    return false;
  }
  if (moved == 0) {
    // Empty journal: there is no entry to anchor on.  Follow from the head
    // instead, so the first entry ever written is delivered, not skipped.
    sd_journal_seek_head(journal);
  }
  return true;
}

[[nodiscard]] bool make_record(sd_journal *journal, LogPayload &record) {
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

  const auto seconds = static_cast<std::time_t>(realtime_usec / 1000000ULL);
  struct tm local_time{};
  localtime_r(&seconds, &local_time);
  char timestamp[32] = {};
  std::strftime(timestamp, sizeof(timestamp), "%b %d %H:%M:%S", &local_time);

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

  std::string line;
  line.reserve(kLogLineCapacity + 32);
  line += timestamp;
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

void sleep_while_running(const std::atomic<bool> &running,
                         std::chrono::milliseconds total) {
  const auto deadline = std::chrono::steady_clock::now() + total;
  while (running.load(std::memory_order_relaxed)) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return;
    }
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    std::this_thread::sleep_for(
        std::chrono::milliseconds{remaining < 100 ? remaining : 100});
  }
}

/// Extract the message part from a dmesg line and format it for the dashboard.
/// Input: "[12345.678901] message" or "[Thu Dec  3 14:00:00 2026] message"
/// Output: "Jan 01 00:00:00 kernel: message"
[[nodiscard]] bool make_dmesg_record(const std::string &raw_line,
                                     LogPayload &record) {
  const auto close = raw_line.find(']');
  if (close == std::string::npos) {
    return false;
  }
  std::string message = raw_line.substr(close + 1);
  std::size_t start = message.find_first_not_of(" \t");
  if (start == std::string::npos) {
    return false;
  }
  message = message.substr(start);
  if (message.empty()) {
    return false;
  }

  const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const auto seconds = static_cast<std::time_t>(now_us / 1000000ULL);
  struct tm local_time{};
  localtime_r(&seconds, &local_time);
  char timestamp[32] = {};
  std::strftime(timestamp, sizeof(timestamp), "%b %d %H:%M:%S", &local_time);

  std::string line;
  line.reserve(kLogLineCapacity + 16);
  line += timestamp;
  line += " kernel: ";
  line += message;

  if (line.size() >= kLogLineCapacity) {
    line.resize(kLogLineCapacity - 4);
    line += "...";
  }

  std::memcpy(record.text.data(), line.data(), line.size());
  record.text[line.size()] = '\0';
  return true;
}

} // namespace

JournalReader::~JournalReader() { stop(); }

void JournalReader::start() {
  if (running_.exchange(true, std::memory_order_relaxed)) {
    return;
  }
  SPDLOG_DEBUG("starting journal reader");
  thread_ = std::thread(&JournalReader::run, this);
  dmesg_running_.store(true, std::memory_order_relaxed);
  dmesg_thread_ = std::thread(&JournalReader::run_dmesg, this);
}

void JournalReader::stop() {
  if (!running_.exchange(false, std::memory_order_relaxed)) {
    return;
  }
  if (thread_.joinable()) {
    thread_.join();
  }
  dmesg_running_.store(false, std::memory_order_relaxed);
  if (dmesg_thread_.joinable()) {
    dmesg_thread_.join();
  }
}

std::vector<LogPayload> JournalReader::take_pending(std::size_t max_records) {
  std::vector<LogPayload> records;
  std::lock_guard<std::mutex> lock(mutex_);

  const std::size_t count = std::min(max_records, pending_.size());
  records.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    records.push_back(std::move(pending_.front()));
    pending_.pop_front();
  }
  return records;
}

JournalReader::Backlog JournalReader::backlog(std::size_t max_records) const {
  std::lock_guard<std::mutex> lock(mutex_);

  Backlog result;
  result.cutoff = next_sequence_;

  const std::size_t count =
      std::min({max_records, recent_count_, kRecentCapacity});
  result.lines.reserve(count);
  const std::size_t start =
      (recent_head_ + kRecentCapacity - count) % kRecentCapacity;
  for (std::size_t index = 0; index < count; ++index) {
    result.lines.push_back(recent_[(start + index) % kRecentCapacity]);
  }
  return result;
}

void JournalReader::seed(const std::vector<LogPayload> &records) {
  for (const auto &record : records) {
    push(record, false);
  }
}

void JournalReader::push(LogPayload record, bool pending) {
  std::lock_guard<std::mutex> lock(mutex_);

  record.sequence = next_sequence_++;
  recent_[recent_head_] = record;
  recent_head_ = (recent_head_ + 1) % kRecentCapacity;
  if (recent_count_ < kRecentCapacity) {
    ++recent_count_;
  }

  if (pending) {
    pending_.push_back(std::move(record));
    while (pending_.size() > kPendingCapacity) {
      pending_.pop_front();
    }
  }
}

void JournalReader::run() {
  bool seeded = false;

  while (running_.load(std::memory_order_relaxed)) {
    sd_journal *journal = nullptr;
    const int opened = sd_journal_open(&journal, SD_JOURNAL_SYSTEM);
    if (opened < 0) {
      SPDLOG_DEBUG("cannot open journal: {}", errno_text(-opened));
      sleep_while_running(running_, std::chrono::seconds(1));
      continue;
    }

    SPDLOG_DEBUG("journal reader attached to the local journal");

    if (!seeded) {
      std::vector<LogPayload> recent;
      recent.reserve(kRecentCapacity);
      sd_journal_seek_tail(journal);
      for (std::size_t index = 0; index < kRecentCapacity; ++index) {
        const int moved = sd_journal_previous(journal);
        if (moved <= 0) {
          break;
        }
        LogPayload record;
        if (make_record(journal, record)) {
          recent.push_back(std::move(record));
        }
      }
      std::reverse(recent.begin(), recent.end());
      seed(recent);
      seeded = true;
      SPDLOG_DEBUG("seeded {} recent journal line(s)", recent.size());
    }

    // The seeding pass above leaves the cursor on the oldest backlog line, so
    // re-anchor on the newest entry before following.
    bool reopen = !anchor_at_tail(journal);
    while (!reopen && running_.load(std::memory_order_relaxed)) {
      const int waited = sd_journal_wait(journal, 500000);
      if (!running_.load(std::memory_order_relaxed)) {
        break;
      }
      if (waited == -EINTR) {
        continue;
      }
      if (waited == 0) {
        continue; // timeout, no new data yet
      }
      if (waited == -ETIMEDOUT) {
        continue;
      }
      if (waited < 0) {
        SPDLOG_DEBUG("journal wait failed: {}; reopening", errno_text(-waited));
        reopen = true;
        break;
      }

      int next = 0;
      while ((next = sd_journal_next(journal)) > 0) {
        LogPayload record;
        if (make_record(journal, record)) {
          push(std::move(record), true);
        }
      }
      if (next < 0) {
        SPDLOG_DEBUG("journal read failed: {}; reopening", errno_text(-next));
        reopen = true;
        break;
      }
    }

    sd_journal_close(journal);
    if (running_.load(std::memory_order_relaxed) && reopen) {
      sleep_while_running(running_, std::chrono::seconds(1));
    }
  }

  SPDLOG_DEBUG("journal reader stopped");
}

void JournalReader::run_dmesg() {
  int pipefd[2];
  if (pipe2(pipefd, O_CLOEXEC) < 0) {
    SPDLOG_DEBUG("cannot create dmesg pipe: {}", errno_text(errno));
    return;
  }

  const pid_t pid = fork();
  if (pid < 0) {
    SPDLOG_DEBUG("cannot fork dmesg follower: {}", errno_text(errno));
    close(pipefd[0]);
    close(pipefd[1]);
    return;
  }

  if (pid == 0) {
    // Child: redirect stdout/stderr to pipe, exec dmesg -w
    dup2(pipefd[1], STDOUT_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    close(pipefd[0]);
    close(pipefd[1]);
    execlp("dmesg", "dmesg", "-w", nullptr);
    _exit(127);
  }

  // Parent
  close(pipefd[1]);

  std::string partial;
  char buffer[1024];

  while (dmesg_running_.load(std::memory_order_relaxed)) {
    struct pollfd pfd = {pipefd[0], POLLIN, 0};
    const int ret = poll(&pfd, 1, 500);
    if (ret < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (ret == 0) {
      continue; // timeout
    }

    const ssize_t n = read(pipefd[0], buffer, sizeof(buffer));
    if (n <= 0) {
      break;
    }

    partial.append(buffer, n);

    // Process complete lines
    std::size_t newline;
    while ((newline = partial.find('\n')) != std::string::npos) {
      std::string raw_line = partial.substr(0, newline);
      partial.erase(0, newline + 1);
      if (raw_line.empty()) {
        continue;
      }
      LogPayload record;
      if (make_dmesg_record(raw_line, record)) {
        push(std::move(record), true);
      }
    }
  }

  close(pipefd[0]);
  kill(pid, SIGTERM);
  int status = 0;
  waitpid(pid, &status, 0);
}

} // namespace opsd
