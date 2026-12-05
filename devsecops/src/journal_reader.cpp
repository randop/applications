#include "config.h"

#include "journal_reader.hpp"

#include "log_reader_helpers.hpp"

#include <liburing.h>
#include <spdlog/spdlog.h>
#include <systemd/sd-journal.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <utility>

#include <poll.h>
#include <unistd.h>

namespace opsd {

// ===========================================================================
// JournalReader
// ===========================================================================

JournalReader::~JournalReader() { stop(); }

JournalReader::JournalReader(std::size_t recent_capacity,
                             std::size_t pending_capacity)
    : recent_capacity_{std::max<std::size_t>(1, recent_capacity)},
      pending_capacity_{std::max<std::size_t>(1, pending_capacity)},
      recent_{recent_capacity_}, recent_head_{0}, recent_count_{0},
      pending_{pending_capacity_} {}

void JournalReader::start() {
  if (running_.exchange(true, std::memory_order_relaxed)) {
    return;
  }
  SPDLOG_DEBUG("starting journal reader");
  thread_ = std::thread(&JournalReader::run, this);
}

void JournalReader::stop() {
  if (!running_.exchange(false, std::memory_order_relaxed)) {
    return;
  }
  if (thread_.joinable()) {
    thread_.join();
  }
}

JournalReader::Backlog JournalReader::backlog(std::size_t max_records) const {
  std::lock_guard<std::mutex> lock(mutex_);

  Backlog result;
  result.cutoff = next_sequence_;

  const std::size_t count =
      std::min({max_records, recent_count_, recent_capacity_});
  result.lines.reserve(count);
  const std::size_t start =
      (recent_head_ + recent_capacity_ - count) % recent_capacity_;
  for (std::size_t index = 0; index < count; ++index) {
    result.lines.push_back(recent_[(start + index) % recent_capacity_]);
  }
  return result;
}

void JournalReader::seed(const std::vector<LogPayload> &records) {
  // Also hand seeded records to clients that connect before initialization
  // completes. Clients connecting afterward receive the history snapshot and
  // the source-specific cutoff suppresses these queued copies.
  for (const auto &record : records) {
    push(record, true);
  }
}

void JournalReader::push(LogPayload record, bool pending) {
  record.source = LogSource::Journal;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    record.sequence = next_sequence_++;
    recent_[recent_head_] = record;
    recent_head_ = (recent_head_ + 1) % recent_capacity_;
    if (recent_count_ < recent_capacity_) {
      ++recent_count_;
    }
  }

  if (pending && !pending_.try_push(record)) {
    const auto dropped = pending_.dropped();
    if ((dropped & (dropped - 1)) == 0) {
      SPDLOG_WARN(
          "journal pending queue full; dropped newest record (total={})",
          dropped);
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
      recent.reserve(recent_capacity_);
      sd_journal_seek_tail(journal);
      for (std::size_t index = 0; index < recent_capacity_; ++index) {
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

    // The seeding pass leaves the cursor on an old backlog line. Re-anchor at
    // the newest entry before following so backlog entries are not replayed.
    bool reopen = !anchor_at_tail(journal);
    struct io_uring ring{};
    bool ring_ready = false;

    if (!reopen) {
      const int ring_result = io_uring_queue_init(8, &ring, 0);
      if (ring_result < 0) {
        SPDLOG_ERROR("journal io_uring initialization failed: {}",
                     errno_text(-ring_result));
        reopen = true;
      } else {
        ring_ready = true;
        SPDLOG_DEBUG("journal io_uring ring initialized (depth 8)");
      }
    }

    const int journal_fd = sd_journal_get_fd(journal);
    if (!reopen && journal_fd < 0) {
      SPDLOG_DEBUG("cannot get journal poll fd: {}; reopening",
                   errno_text(-journal_fd));
      reopen = true;
    }

    auto drain_entries = [&]() -> bool {
      int next = 0;
      while ((next = sd_journal_next(journal)) > 0) {
        LogPayload record;
        if (make_record(journal, record)) {
          push(std::move(record), true);
        }
      }
      if (next < 0) {
        SPDLOG_DEBUG("journal read failed: {}; reopening", errno_text(-next));
        return false;
      }
      return true;
    };

    bool poll_pending = false;
    while (!reopen && running_.load(std::memory_order_relaxed)) {
      if (!poll_pending) {
        const int events = sd_journal_get_events(journal);
        if (events < 0) {
          SPDLOG_DEBUG("cannot get journal poll events: {}; reopening",
                       errno_text(-events));
          reopen = true;
          break;
        }

        auto *sqe = io_uring_get_sqe(&ring);
        if (sqe == nullptr) {
          SPDLOG_ERROR("journal io_uring submission queue is full");
          reopen = true;
          break;
        }
        io_uring_prep_poll_add(sqe, journal_fd, static_cast<unsigned>(events));
        io_uring_sqe_set_data64(sqe, 1);
        const int submitted = io_uring_submit(&ring);
        if (submitted < 0) {
          SPDLOG_DEBUG("journal poll submission failed: {}; reopening",
                       errno_text(-submitted));
          reopen = true;
          break;
        }
        poll_pending = true;
      }

      struct io_uring_cqe *cqe = nullptr;
      struct __kernel_timespec timeout{};
      timeout.tv_sec = 0;
      timeout.tv_nsec = 250000000L;
      const int waited = io_uring_wait_cqe_timeout(&ring, &cqe, &timeout);

      if (waited == -ETIME) {
        // sd-journal also exposes a time-based invalidation deadline. Calling
        // process on this bounded timeout handles it without blocking log IO.
        if (!running_.load(std::memory_order_relaxed)) {
          break;
        }
        const int processed = sd_journal_process(journal);
        if (processed < 0) {
          SPDLOG_DEBUG("journal process failed: {}; reopening",
                       errno_text(-processed));
          reopen = true;
          break;
        }
        if (processed > 0 && !drain_entries()) {
          reopen = true;
        }
        continue; // The one-shot poll request remains in flight.
      }
      if (waited == -EINTR) {
        continue;
      }
      if (waited < 0) {
        SPDLOG_DEBUG("journal io_uring wait failed: {}; reopening",
                     errno_text(-waited));
        reopen = true;
        break;
      }

      const int poll_result = cqe->res;
      io_uring_cqe_seen(&ring, cqe);
      poll_pending = false;
      if (poll_result < 0) {
        if (poll_result != -ECANCELED) {
          SPDLOG_DEBUG("journal poll failed: {}; reopening",
                       errno_text(-poll_result));
          reopen = true;
        }
        break;
      }

      const int processed = sd_journal_process(journal);
      if (processed < 0) {
        SPDLOG_DEBUG("journal process failed: {}; reopening",
                     errno_text(-processed));
        reopen = true;
        break;
      }
      if (!drain_entries()) {
        reopen = true;
      }
    }

    // queue_exit cancels the outstanding one-shot poll when shutdown was
    // requested while the journal descriptor was idle.
    if (ring_ready) {
      io_uring_queue_exit(&ring);
    }
    sd_journal_close(journal);

    if (running_.load(std::memory_order_relaxed) && reopen) {
      sleep_while_running(running_, std::chrono::seconds(1));
    }
  }

  SPDLOG_DEBUG("journal reader stopped");
}

} // namespace opsd
